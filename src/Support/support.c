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

#include "Support.h"
#include "nemo_core.h"
#include "generated/nemo_linux_offsets.h"
#include "nemo_platform_memory.h"

static void nemo_dispatch_cps_frame_in_context(struct TaskFrame *frame);
void nemo_trampoline_direct(struct TaskFrame *frame);
// Both are defined below, but nemo_trampoline_direct resumes a parent frame and
// so needs them in scope first.
void nemo_trampoline(struct TaskFrame *frame);
// A chain entered by a C caller that continues once the chain comes back:
// transformed code is preserve_none and keeps nothing of
// x19-x28 for whoever called into it, so this keeps them. A tail call into
// a chain needs none of it: C restores x19-x28 before a tail call, and they
// pass through the chain as its slots.
void nemo_cps_call(void (*fn)(struct TaskFrame *), struct TaskFrame *frame);
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl nemo_cps_call\n"
    ".type nemo_cps_call, %function\n"
    "nemo_cps_call:\n"
    "    stp  x29, x30, [sp, #-96]!\n"
    "    mov  x29, sp\n"
    "    stp  x19, x20, [sp, #16]\n"
    "    stp  x21, x22, [sp, #32]\n"
    "    stp  x23, x24, [sp, #48]\n"
    "    stp  x25, x26, [sp, #64]\n"
    "    stp  x27, x28, [sp, #80]\n"
    "    mov  x16, x0\n"
    "    mov  x0, x1\n"
    "    mov  x1, xzr\n"
    "    blr  x16\n"
    "    ldp  x19, x20, [sp, #16]\n"
    "    ldp  x21, x22, [sp, #32]\n"
    "    ldp  x23, x24, [sp, #48]\n"
    "    ldp  x25, x26, [sp, #64]\n"
    "    ldp  x27, x28, [sp, #80]\n"
    "    ldp  x29, x30, [sp], #96\n"
    "    ret\n"
    ".size nemo_cps_call, .-nemo_cps_call\n");
void slab_free_frame(void *frame);
extern void nemo_dispatch_cps_frame(struct TaskFrame *frame);

void *nemo_core_idle(unsigned int core);
static void nemo_leave_cpu(const struct TaskFrame *frame);
int nemo_core_is_up(int core);
void nemo_request_resched(void *task);
static void nemo_runnable(void *frame);
static bool nemo_task_allowed_on(const void *task, unsigned int core);
static unsigned int nemo_fallback_core(unsigned int here);
static void nemo_runq_push(unsigned int core, void *frame, bool placed);
static void nemo_kick_idle(unsigned int core);
static void nemo_runq_push_head(unsigned int core, void *frame);
static unsigned int nemo_rt_lowest(void *t, unsigned int skip);
static int32_t nemo_core_prio(unsigned int core);
static bool nemo_rt_pullable(unsigned int core, int32_t limit);
static void nemo_wake_preempt(unsigned int to, void *woken, const void *frame,
                              void *known);

// Boundary ring entry: every EL0 crossing is recorded and printed only when a
// fault happens. The faulting process is not knowable in advance, and printing
// at each crossing floods the console before it is reached.
struct nemo_bring_ent {
    int32_t pid; uint8_t kind; uint64_t id;
    uintptr_t pc, sp, x30, x29, x0;
};

// Every user clone, with the parent's musl exit-lock value at that instant.
// The stranded child blocks in musl's exit() because its copy of that lock is
// already held, so the question is which clone carried a held lock across --
// and that is only answerable from the history, not from the final state.
struct nemo_cring_ent {
    int32_t ppid; int32_t cpid; uint64_t flags;
    uint64_t stack; uint64_t fn; uint32_t plock; uint32_t ptid_lock;
};

// Every futex syscall, with the caller's return address. The value alone
// cannot name the userspace call site, and process->pc is set at creation
// rather than per trap -- it read __clone's post-svc address for the child
// and _dlstart for the parent, which identifies the processes but not the
// lock. x30 at the svc is the address in libc that called the syscall
// wrapper, and page offsets survive mmap, so it resolves against
// ld-musl-aarch64.so.1 without knowing the load base.
struct nemo_fring_ent {
    int32_t pid; uint64_t uaddr; uint32_t op; uint32_t val;
    uintptr_t pc; uintptr_t x30;
    // A private futex's key is (mm, address): waiter and waker need one mm.
    void *mm; void *task;
    // Installed TTBR0 beside the mm's pgd, and the word read back through PA.
    uint64_t ttbr0; uint64_t pgd; uint64_t pa; uint32_t word;
};

// A missing or undefined CPS handler must never degrade
// into a silent, unobservable "idle event loop" -- the exact failure mode
// this guard makes visible instead of swallowing.
// Bounded reporting for the bad-handler guard below.
#define NEMO_BAD_HANDLER_REPORT_LIMIT 8
static unsigned long nemo_bad_handler_reports;
static uint32_t nemo_bad_handler_count;

// Placed by the linker scripts around .text.
extern char __nemo_text_start[];
extern char __nemo_text_end[];

// Is the BRK #0x800 at this pc a WARN (resumable) or a BUG (not)? arm64 emits
// the same immediate for both and records the difference in __bug_table
// (BUGFLAG_WARNING). Resuming past a BUG runs the first instruction of whatever
// function the linker placed next, since BUG() is unreachable. Entries use
// relative pointers (CONFIG_GENERIC_BUG_RELATIVE_POINTERS) and carry file and
// line (CONFIG_DEBUG_BUGVERBOSE); an entry that cannot be found is a BUG.
extern char __start___bug_table[];
extern char __stop___bug_table[];

struct nemo_bug_entry {
    int32_t bug_addr_disp;
    int32_t file_disp;
    uint16_t line;
    uint16_t flags;
};
#define NEMO_BUGFLAG_WARNING 1u
#define NEMO_BUGFLAG_ONCE    2u
#define NEMO_BUGFLAG_DONE    4u

uintptr_t nemo_heap_limit(void);
static bool nemo_in_segment(uintptr_t f);
// Under CPS the call stack is the frame's parent chain, and a WARN or BUG names
// only its pc. Print the chain from the trapping function's frame in x19 (saved
// at +152 by SAVE_ALL_REGISTERS): heap frames, those on the running task's
// kernel stack, and those in its stack segments. Then who was running
// and the return address, to name the caller of a WARN whose function was inlined.
static void nemo_bug_print_chain(const uint64_t *regs) {
    uintptr_t f = regs ? (uintptr_t)regs[19] : 0;
    uintptr_t lo = (uintptr_t)get_free_ram_start(), hi = nemo_heap_limit();
    void *t = nemo_this_core()->ctx.current;
    uintptr_t slo = t ? *(uintptr_t *)((char *)t + NEMO_TASK_STACK_OFFSET) : 0;
    uintptr_t shi = slo ? slo + NEMO_THREAD_SIZE : 0;
    if (regs)
        _printk_sync("[NEMO-BUG]   task %p pid %d comm %.16s cpu %u lr %p\n", t,
                     t ? *(int32_t *)((char *)t + NEMO_TASK_PID_OFFSET) : -1,
                     t ? (char *)t + NEMO_TASK_COMM_OFFSET : "-",
                     t ? *(uint32_t *)((char *)t + NEMO_TASK_TI_CPU_OFFSET) : 0u,
                     (void *)(uintptr_t)regs[30]);
    for (int i = 0; i < 12 && ((f >= lo && f + 16 <= hi) || (f >= slo && f + 16 <= shi) ||
                                nemo_in_segment(f));
         ++i) {
        const uintptr_t *w = (const uintptr_t *)f;
        _printk_sync("[NEMO-BUG]   %p (frame %p state %u)\n", (void *)w[0],
                     (void *)f, *(const uint32_t *)(f + 16));
        f = w[1];
    }
}

// A WARN_ON_ONCE's first hit sets BUGFLAG_DONE in its entry, as report_bug()
// does, so _ONCE means once; the section is writable.
int nemo_bug_is_warning(uintptr_t pc, const uint64_t *regs);
int nemo_bug_is_warning(uintptr_t pc, const uint64_t *regs) {
    static unsigned long nemo_bug_reports;
    struct nemo_bug_entry *e = (struct nemo_bug_entry *)__start___bug_table;
    const struct nemo_bug_entry *end =
        (const struct nemo_bug_entry *)__stop___bug_table;
    for (; e < end; ++e) {
        uintptr_t addr = (uintptr_t)&e->bug_addr_disp + (intptr_t)e->bug_addr_disp;
        if (addr != pc) continue;
        int warning = (e->flags & NEMO_BUGFLAG_WARNING) != 0;
        int done = (e->flags & NEMO_BUGFLAG_DONE) != 0;
        if (warning && (e->flags & NEMO_BUGFLAG_ONCE)) {
            if (done) return 1;
            e->flags |= NEMO_BUGFLAG_DONE;
        }
        const char *file =
            (const char *)((uintptr_t)&e->file_disp + (intptr_t)e->file_disp);
        if (!warning || nemo_bug_reports++ < 64UL)
            _printk_sync("[NEMO-BUG] %s at %s:%u (pc %p flags %u)\n",
                         warning ? "WARNING" : "kernel BUG",
                         file ? file : "?", (unsigned)e->line,
                         (void *)pc, (unsigned)e->flags);
        if (!warning || nemo_bug_reports <= 64UL) nemo_bug_print_chain(regs);
        return warning;
    }
    _printk_sync("[NEMO-BUG] BRK #0x800 at %p with no __bug_table entry "
                 "(table %p..%p); treating as fatal\n",
                 (void *)pc, (void *)__start___bug_table,
                 (void *)__stop___bug_table);
    return 0;
}

// See __wrap_kvfree_call_rcu: RCU-deferred frees, counted rather than queued.
unsigned long nemo_kfree_deferred;

void nemo_report_bad_handler(struct TaskFrame *frame);

// Enter a frame's handler, with a resumed call's result in x1; a fresh
// entry ignores x1, so it is loaded for every entry. In assembly because the
// handler takes more arguments than a C tail call can pass. The handler must
// lie in the image's text (__nemo_text_start is 64 KB aligned, so adrp alone
// bounds it) or a module's: a corrupted RCU callback list once gave a
// heap address as a handler, and the range check reports every such case.
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl nemo_trampoline_direct\n"
    ".hidden nemo_trampoline_direct\n"
    ".type nemo_trampoline_direct, %function\n"
    "nemo_trampoline_direct:\n"
    "    cbz x0, 2f\n"
    "    ldr x16, [x0]\n"
    "    adrp x17, __nemo_text_start\n"
    "    cmp x16, x17\n"
    "    adrp x17, __nemo_text_end\n"
    "    add x17, x17, :lo12:__nemo_text_end\n"
    "    ccmp x16, x17, #2, hs\n"
    "    b.hs 1f\n"
    "3:  ldr x1, [x0, #40]\n"
    "    br x16\n"
    "1:  ldr x17, =" NEMO_XSTR(NEMO_MODULES_VADDR) "\n"
    "    cmp x16, x17\n"
    "    ldr x17, =" NEMO_XSTR(NEMO_MODULES_END) "\n"
    "    ccmp x16, x17, #2, hs\n"
    "    b.lo 3b\n"
    "    b nemo_report_bad_handler\n"
    "2:  ret\n"
    ".ltorg\n"
    ".size nemo_trampoline_direct, .-nemo_trampoline_direct\n");

// Out of line and cold: nemo_trampoline_direct branches here for a report that
// never happens. Reports the first few and then only counts, so a bad handler
// in a loop (rcu_do_batch) does not flood the serial port. It does not resume
// the parent: that lets rcu_do_batch walk further into a corrupt list, and
// stopping the one frame contains the damage to the subsystem that owns it.
__attribute__((noinline, cold, visibility("hidden")))
void nemo_report_bad_handler(struct TaskFrame *frame) {
    void (*cps_func)(struct TaskFrame *) = (void (*)(struct TaskFrame *))frame->handler;
    struct TaskFrame *parent = frame->parent_job;
    if (nemo_bad_handler_reports++ < NEMO_BAD_HANDLER_REPORT_LIMIT) {
        void *t = frame->virtual_task_struct;
        _printk_sync("[NEMO-FATAL] nemo_trampoline: bad frame->handler %p! frame=%p state=%d parent=%p parent_handler=%p parent_state=%d task=%p comm=%.16s pid=%d flags=%x\n",
                     (void *)cps_func, (void *)frame, frame->state, parent,
                     parent ? (void *)parent->handler : NULL,
                     parent ? parent->state : -1, t,
                     t ? (const char *)t + NEMO_TASK_COMM_OFFSET : "",
                     t ? *(const int32_t *)((const char *)t + NEMO_TASK_PID_OFFSET) : -1,
                     t ? *(const uint32_t *)((const char *)t + NEMO_TASK_FLAGS_OFFSET) : 0);
    }
    nemo_bad_handler_count++;
}

// Per-core event counts (struct nemo_perf_core), summed where reported.
static unsigned long nemo_perf_sum_irq_chains(void) {
    unsigned long n = 0;
    for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c)
        if (nemo_core_of(c)) n += nemo_core_of(c)->perf.irq_chains;
    return n;
}
static unsigned long nemo_perf_sum_irq_completed(void) {
    unsigned long n = 0;
    for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c)
        if (nemo_core_of(c)) n += nemo_core_of(c)->perf.irq_completed;
    return n;
}
#define NEMO_PERF(field) (nemo_this_core()->perf.field++)

void slab_free_frame(void *frame);
void *slab_alloc_frame(unsigned long size);
static void nemo_slab_free_block(void *p);   /* a block that is not a frame */
unsigned long nemo_cps_frame_bytes(const void *handler, unsigned long floor);
#define NEMO_CPS_FRAME_STAMP 0x4e435053U   /* "NCPS", NemoCPSPass.cpp */
// The frame a transformed function needs, from the stamp the pass puts in
// the eight bytes before its entry; `floor` for anything else. A handler is
// the kernel image's or a loadable module's: modules are transformed as the
// kernel is, and their text lies in the modules area below the
// image.
static inline unsigned long nemo_cps_frame_bytes_inline(const void *handler,
                                                        unsigned long floor) {
    extern char _stext[], _etext[];
    uintptr_t h = (uintptr_t)handler;
    bool image = h >= (uintptr_t)_stext + 8U && h < (uintptr_t)_etext;
#ifdef NEMO_MODULES_VADDR
    bool module = h >= (uintptr_t)NEMO_MODULES_VADDR + 8U && h < (uintptr_t)NEMO_MODULES_END;
#else
    bool module = false;
#endif
    if (!image && !module) return floor;
    uint64_t stamp;
    __builtin_memcpy(&stamp, (const void *)(h - 8U), sizeof(stamp));
    if ((uint32_t)(stamp >> 32) != NEMO_CPS_FRAME_STAMP) return floor;
    unsigned long need = (unsigned long)(uint32_t)stamp;
    return need > floor ? need : floor;
}
void enqueue_task_global(void *frame);
void *memcpy(void *dest, const void *src, unsigned long size);

// Linux's assembly routines are called natively by transformed code:
// NemoCPSPass knows them as the functions its module declares but the link's
// inputs define (scripts/kernel/cps_lto_ld.sh). The mem*/str* routines used to be
// shadowed here, under their own names, by TaskFrame adapters. What remains
// are the adapters the pass maps by name (getNativeBoundaryAdapter).
extern unsigned long __arch_copy_to_user(
    void *to, const void *from, unsigned long count);
extern unsigned long __arch_copy_from_user(
    void *to, const void *from, unsigned long count);
extern unsigned long __arch_clear_user(void *to, unsigned long count);
extern void __pi_caches_clean_inval_pou(unsigned long start,
                                        unsigned long end);
extern void __pi_dcache_clean_inval_poc(unsigned long start,
                                        unsigned long end);
extern void __pi_dcache_inval_poc(unsigned long start, unsigned long end);
extern void __pi_dcache_clean_poc(unsigned long start, unsigned long end);
extern void __pi_dcache_clean_pop(unsigned long start, unsigned long end);
extern void __pi_clear_page(void *page);
// map_range's fifth parameter is pgprot_t, a struct with a single unsigned
// long member; AAPCS passes such a struct in one general register, so an
// unsigned long here is the same call.
extern void __pi_map_range(unsigned long *pte, unsigned long start,
                           unsigned long end, unsigned long pa,
                           unsigned long prot, int level, void *tbl,
                           _Bool may_use_cont, unsigned long va_offset);
extern void __pi_copy_page(void *to, const void *from);
extern void __arm_smccc_smc(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    void *res, void *quirk);
extern void __arm_smccc_hvc(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    void *res, void *quirk);
extern void arm_smccc_1_2_hvc(const void *args, void *res);
extern void arm_smccc_1_2_smc(const void *args, void *res);

// A native routine's adapter returning to its caller: the caller is the
// same task's, whose context is installed, and a frame on the stack is
// popped, not freed.
#define NEMO_COMPLETE_NATIVE_LEAF(frame_, result_)                       \
    do {                                                                 \
        struct TaskFrame *parent_ = (frame_)->parent_job;                \
        if (parent_) parent_->yield_val = (int64_t)(intptr_t)(result_);  \
        if (!(frame_)->on_stack) slab_free_frame(frame_);                \
        if (parent_) {                                                   \
            __attribute__((musttail)) return nemo_trampoline_direct(parent_); \
        }                                                                \
        return;                                                          \
    } while (0)

#define NEMO_COMPLETE_NATIVE_VOID(frame_)                                \
    do {                                                                 \
        struct TaskFrame *parent_ = (frame_)->parent_job;                \
        if (!(frame_)->on_stack) slab_free_frame(frame_);                \
        if (parent_) {                                                   \
            __attribute__((musttail)) return nemo_trampoline_direct(parent_); \
        }                                                                \
        return;                                                          \
    } while (0)

void nemo_cps_caches_clean_inval_pou(struct TaskFrame *frame) {
    unsigned long start = *(unsigned long *)((char *)frame + 48);
    unsigned long end = *(unsigned long *)((char *)frame + 56);
    __pi_caches_clean_inval_pou(start, end);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_dcache_clean_inval_poc(struct TaskFrame *frame) {
    unsigned long start = *(unsigned long *)((char *)frame + 48);
    unsigned long end = *(unsigned long *)((char *)frame + 56);
    __pi_dcache_clean_inval_poc(start, end);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_dcache_inval_poc(struct TaskFrame *frame) {
    unsigned long start = *(unsigned long *)((char *)frame + 48);
    unsigned long end = *(unsigned long *)((char *)frame + 56);
    __pi_dcache_inval_poc(start, end);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_dcache_clean_poc(struct TaskFrame *frame) {
    unsigned long start = *(unsigned long *)((char *)frame + 48);
    unsigned long end = *(unsigned long *)((char *)frame + 56);
    __pi_dcache_clean_poc(start, end);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_dcache_clean_pop(struct TaskFrame *frame) {
    unsigned long start = *(unsigned long *)((char *)frame + 48);
    unsigned long end = *(unsigned long *)((char *)frame + 56);
    __pi_dcache_clean_pop(start, end);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_clear_page(struct TaskFrame *frame) {
    void *page = *(void **)((char *)frame + 48);
    __pi_clear_page(page);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_copy_page(struct TaskFrame *frame) {
    void *to = *(void **)((char *)frame + 48);
    const void *from = *(const void **)((char *)frame + 56);
    __pi_copy_page(to, from);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

// map_range(pte, start, end, pa, prot, level, tbl, may_use_cont, va_offset).
// The pass's frame is a struct of the argument types in order, so int and
// _Bool each take an eight-byte slot between the pointers around them.
void nemo_cps_map_range(struct TaskFrame *frame) {
    unsigned long *pte = *(unsigned long **)((char *)frame + 48);
    unsigned long start = *(unsigned long *)((char *)frame + 56);
    unsigned long end = *(unsigned long *)((char *)frame + 64);
    unsigned long pa = *(unsigned long *)((char *)frame + 72);
    unsigned long prot = *(unsigned long *)((char *)frame + 80);
    int level = *(int *)((char *)frame + 88);
    void *tbl = *(void **)((char *)frame + 96);
    _Bool may_use_cont = *(unsigned char *)((char *)frame + 104) != 0;
    unsigned long va_offset = *(unsigned long *)((char *)frame + 112);
    __pi_map_range(pte, start, end, pa, prot, level, tbl, may_use_cont,
                   va_offset);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

// Linux's uaccess routines, called from transformed code. Resolving a fault
// may sleep, so it is split as Linux's copy-and-fault-in loops split it: the
// fault entry records it and applies fixup_exception; the CPS adapter resolves
// it through do_mem_abort as a child and runs the idempotent copy again. A
// second fault at the same address returns the count not copied (-EFAULT).
// Frame: arguments at +48; +96 the pt_regs for do_mem_abort; +104 retries;
// +112 the faulting address; state 1 is the return from do_mem_abort.
extern void do_mem_abort(struct TaskFrame *frame);
unsigned long nemo_uaccess_resolved;
unsigned long nemo_uaccess_unresolved;

#define NEMO_UACCESS_COPY_TO   0
#define NEMO_UACCESS_COPY_FROM 1
#define NEMO_UACCESS_CLEAR     2

// Returns the frame to run next: do_mem_abort's, or the caller's. A fresh call
// clears +104 and +112 because only a frame's header is zeroed, and a
// previous adapter's address there read as a repeated fault. do_mem_abort gets
// registers as the kernel took the fault, EL1h at the uaccess pc, so an
// unresolvable fault ends in fixup_exception rather than an oops.
static struct TaskFrame *nemo_cps_uaccess(struct TaskFrame *frame, int kind) {
    unsigned int core = get_core_id();
    char *regs = *(char **)((char *)frame + 96);
    if (frame->state == 1) {
        nemo_slab_free_block(regs);
        *(char **)((char *)frame + 96) = NULL;
        frame->state = 0;
    } else {
        *(char **)((char *)frame + 96) = NULL;
        *(uint64_t *)((char *)frame + 104) = 0;
        *(uint64_t *)((char *)frame + 112) = 0;
    }
    void *to = *(void **)((char *)frame + 48);
    unsigned long left;
    struct nemo_uaccess_state *u = &nemo_core_of(core)->uaccess;
    u->far = 0;
    __atomic_store_n(&u->active, 1, __ATOMIC_RELAXED);
    if (kind == NEMO_UACCESS_CLEAR) {
        left = __arch_clear_user(to, *(unsigned long *)((char *)frame + 56));
    } else {
        const void *from = *(const void **)((char *)frame + 56);
        unsigned long count = *(unsigned long *)((char *)frame + 64);
        left = kind == NEMO_UACCESS_COPY_TO
                   ? __arch_copy_to_user(to, from, count)
                   : __arch_copy_from_user(to, from, count);
    }
    __atomic_store_n(&u->active, 0, __ATOMIC_RELAXED);

    uint64_t far = u->far;
    uint64_t *retries = (uint64_t *)((char *)frame + 104);
    uint64_t *last = (uint64_t *)((char *)frame + 112);
    if (left && far && !(*retries && *last == far)) {
        *retries += 1;
        *last = far;
        regs = slab_alloc_frame(NEMO_PT_REGS_SIZE);
        struct TaskFrame *call = nemo_call_frame(
            (const void *)do_mem_abort,
            nemo_cps_frame_bytes((const void *)do_mem_abort, 256), frame,
            frame->virtual_task_struct);
        if (!regs || !call) {
            _printk_sync("[NEMO-FATAL] uaccess: no frame to resolve a fault\n");
            for (;;) __asm__ volatile("wfe");
        }
        *(uint64_t *)(regs + 256) = u->pc;
        *(uint64_t *)(regs + 264) = 0x5;
        *(char **)((char *)frame + 96) = regs;
        frame->state = 1;
        *(uint64_t *)((char *)call + 48) = far;
        *(uint64_t *)((char *)call + 56) = u->esr;
        *(char **)((char *)call + 64) = regs;
        return call;
    }
    if (*retries) {
        if (left) nemo_uaccess_unresolved++;
        else nemo_uaccess_resolved++;
    }
    struct TaskFrame *parent = frame->parent_job;
    if (parent) parent->yield_val = (int64_t)left;
    if (!frame->on_stack) slab_free_frame(frame);
    return parent;
}

// Entering the frame an adapter goes on to: its caller, or the fault's
// do_mem_abort, both of this task, whose context is installed -- no
// trampoline check to make.
void nemo_cps_arch_copy_to_user(struct TaskFrame *frame) {
    struct TaskFrame *next = nemo_cps_uaccess(frame, NEMO_UACCESS_COPY_TO);
    if (next) __attribute__((musttail)) return nemo_trampoline_direct(next);
}

void nemo_cps_arch_copy_from_user(struct TaskFrame *frame) {
    struct TaskFrame *next = nemo_cps_uaccess(frame, NEMO_UACCESS_COPY_FROM);
    if (next) __attribute__((musttail)) return nemo_trampoline_direct(next);
}

void nemo_cps_arch_clear_user(struct TaskFrame *frame) {
    struct TaskFrame *next = nemo_cps_uaccess(frame, NEMO_UACCESS_CLEAR);
    if (next) __attribute__((musttail)) return nemo_trampoline_direct(next);
}

// Called by the kernel page-fault entry: a fault inside a uaccess routine run
// by nemo_cps_uaccess is recorded and fixed up, not resolved here.
// fixup_exception does not sleep, so it runs to completion here; a pc it does
// not move has no fixup and was not a uaccess instruction after all.
extern void fixup_exception(struct TaskFrame *frame);
static int nemo_fixup_uaccess_fault(uintptr_t far, uint64_t esr, void *regs) {
    unsigned int core = get_core_id();
    struct nemo_uaccess_state *u = &nemo_core_of(core)->uaccess;
    if (!__atomic_load_n(&u->active, __ATOMIC_RELAXED)) return 0;
    u->active = 0;
    u->far = far;
    u->esr = esr;
    u->pc = *(uint64_t *)((char *)regs + 256);
    struct TaskFrame *f = nemo_call_frame(
        (const void *)fixup_exception,
        nemo_cps_frame_bytes((const void *)fixup_exception, 256), NULL,
        nemo_core_of(core)->ctx.current);
    if (!f) return 0;
    *(void **)((char *)f + 48) = regs;
    *(uint64_t *)((char *)f + 56) = esr;
    uint64_t pc_before = u->pc;
    nemo_cps_call(nemo_trampoline, f);
    if (*(uint64_t *)((char *)regs + 256) == pc_before) {
        u->far = 0;
        return 0;
    }
    return 1;
}

// The exception-table entry of an instruction: Linux's own table, sorted
// (sort_main_extable). Entries are relative: insn and fixup to their own
// field, then the type and its data.
struct nemo_extable_entry { int32_t insn, fixup; int16_t type, data; };
extern const struct nemo_extable_entry __start___ex_table[], __stop___ex_table[];
#define NEMO_EX_TYPE_UACCESS_ERR_ZERO 2
static int nemo_extable_type(uintptr_t pc) {
    const struct nemo_extable_entry *lo = __start___ex_table, *hi = __stop___ex_table;
    while (lo < hi) {
        const struct nemo_extable_entry *mid = lo + (hi - lo) / 2;
        uintptr_t insn = (uintptr_t)&mid->insn + (intptr_t)mid->insn;
        if (insn == pc) return mid->type;
        if (insn < pc) lo = mid + 1;
        else hi = mid;
    }
    return -1;
}

// A fault at an inline user access: recorded for the
// nemo_uaccess_fault_resolve its fixup exit calls, and fixed up, so the
// access leaves through its fixup now and its function can wait on the fault.
static int nemo_fixup_inline_uaccess_fault(uintptr_t far, uint64_t esr, void *regs) {
    uint64_t pc = *(uint64_t *)((char *)regs + 256);
    if (nemo_extable_type(pc) != NEMO_EX_TYPE_UACCESS_ERR_ZERO) return 0;
    unsigned int core = get_core_id();
    struct TaskFrame *f = nemo_call_frame(
        (const void *)fixup_exception,
        nemo_cps_frame_bytes((const void *)fixup_exception, 256), NULL,
        nemo_core_of(core)->ctx.current);
    if (!f) return 0;
    *(void **)((char *)f + 48) = regs;
    *(uint64_t *)((char *)f + 56) = esr;
    nemo_cps_call(nemo_trampoline, f);
    if (*(uint64_t *)((char *)regs + 256) == pc) return 0;
    struct nemo_uaccess_state *u = &nemo_core_of(core)->uaccess;
    u->far = far;
    u->esr = esr;
    u->pc = pc;
    u->pending = 1;
    return 1;
}

// The fixup exit of an inline user access asks whether to run it again. The
// fault this core recorded goes to do_mem_abort as a child that may sleep, on
// registers as the kernel took it. A fault Linux cannot resolve ends in
// fixup_exception, which moves the pc: the answer is then 0 and the fixup
// stands, as under pagefault_disable; otherwise 1. No fault recorded is 0.
// Frame: +96 the pt_regs; +104 the access's pc; state 1 is the return from
// do_mem_abort.
static struct TaskFrame *nemo_uaccess_resolve_step(struct TaskFrame *frame) {
    int64_t again = 0;
    if (frame->state == 1) {
        char *regs = *(char **)((char *)frame + 96);
        again = *(uint64_t *)(regs + 256) == *(uint64_t *)((char *)frame + 104);
        nemo_slab_free_block(regs);
        if (again) nemo_uaccess_resolved++;
        else nemo_uaccess_unresolved++;
    } else {
        struct nemo_uaccess_state *u = &nemo_this_core()->uaccess;
        if (u->pending) {
            u->pending = 0;
            char *regs = slab_alloc_frame(NEMO_PT_REGS_SIZE);
            struct TaskFrame *call = nemo_call_frame(
                (const void *)do_mem_abort,
                nemo_cps_frame_bytes((const void *)do_mem_abort, 256), frame,
                frame->virtual_task_struct);
            if (!regs || !call) {
                _printk_sync("[NEMO-FATAL] uaccess: no frame to resolve a fault\n");
                for (;;) __asm__ volatile("wfe");
            }
            for (unsigned int i = 0; i < NEMO_PT_REGS_SIZE / 8; ++i)
                ((uint64_t *)regs)[i] = 0;
            *(uint64_t *)(regs + 256) = u->pc;
            *(uint64_t *)(regs + 264) = 0x5;
            *(char **)((char *)frame + 96) = regs;
            *(uint64_t *)((char *)frame + 104) = u->pc;
            frame->state = 1;
            *(uint64_t *)((char *)call + 48) = u->far;
            *(uint64_t *)((char *)call + 56) = u->esr;
            *(char **)((char *)call + 64) = regs;
            return call;
        }
    }
    struct TaskFrame *parent = frame->parent_job;
    if (parent) parent->yield_val = again;
    if (!frame->on_stack) slab_free_frame(frame);
    return parent;
}

void nemo_cps_uaccess_fault_resolve(struct TaskFrame *frame) {
    struct TaskFrame *next = nemo_uaccess_resolve_step(frame);
    if (next) __attribute__((musttail)) return nemo_trampoline_direct(next);
}

struct nemo_smccc_frame {
    struct TaskFrame header;
    uint64_t args[8];
    void *res;
    void *quirk;
};

struct nemo_smccc_1_2_frame {
    struct TaskFrame header;
    const void *args;
    void *res;
};

void nemo_cps_arm_smccc_smc(struct TaskFrame *frame) {
    struct nemo_smccc_frame *smccc = (struct nemo_smccc_frame *)frame;
    __arm_smccc_smc(
        smccc->args[0], smccc->args[1], smccc->args[2], smccc->args[3],
        smccc->args[4], smccc->args[5], smccc->args[6], smccc->args[7],
        smccc->res, smccc->quirk);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_arm_smccc_hvc(struct TaskFrame *frame) {
    struct nemo_smccc_frame *smccc = (struct nemo_smccc_frame *)frame;
    __arm_smccc_hvc(
        smccc->args[0], smccc->args[1], smccc->args[2], smccc->args[3],
        smccc->args[4], smccc->args[5], smccc->args[6], smccc->args[7],
        smccc->res, smccc->quirk);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_arm_smccc_1_2_hvc(struct TaskFrame *frame) {
    struct nemo_smccc_1_2_frame *smccc =
        (struct nemo_smccc_1_2_frame *)frame;
    arm_smccc_1_2_hvc(smccc->args, smccc->res);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

void nemo_cps_arm_smccc_1_2_smc(struct TaskFrame *frame) {
    struct nemo_smccc_1_2_frame *smccc =
        (struct nemo_smccc_1_2_frame *)frame;
    arm_smccc_1_2_smc(smccc->args, smccc->res);
    NEMO_COMPLETE_NATIVE_VOID(frame);
}

// Defined with the allocator further down; declared here because kfree is the
// only free entry point that appears this early in the file.
void nemo_object_free(void *ptr);

static inline void *nemo_lin(void *p) {
    return p;
}

static inline void *nemo_unlin(void *p) {
    return p;
}

#undef NEMO_COMPLETE_NATIVE_VOID
#undef NEMO_COMPLETE_NATIVE_LEAF

// === NemoOS Async Scheduler Integration ===

// Explicitly mapped to the .data section to ensure atomic initialization to 0 immediately upon binary load, preventing BSS race conditions

//===----------------------------------------------------------------------===//
// Dynamic Physical Memory Bounds Resolution (Slab Allocator Integration)
//===----------------------------------------------------------------------===//

// nemoOS's frame heap is part of the image, so arm64_memblock_init
// reserves it with _text.._end and Linux's buddy allocator never hands its
// pages out. Its size is what nemoOS needs, not a share of RAM: frames live on
// their tasks' kernel stacks, and the heap holds only those with no
// room there, recycled per core, with the event loop's cgroup nodes.
// LTP's default scenario peaks at 4-8 MiB ([NEMO-ARENA] reports each doubling);
// every byte here is one Linux does not get.
// A board that runs deeper chains than LTP does builds it larger with
// -DNEMO_HEAP_MIB=N: the heap is part of the image, so its size is fixed at link.
#ifndef NEMO_HEAP_MIB
#define NEMO_HEAP_MIB 16UL
#endif
#define NEMO_HEAP_BYTES (NEMO_HEAP_MIB * 1024UL * 1024UL)
static uint8_t nemo_frame_heap[NEMO_HEAP_BYTES]
    __attribute__((aligned(0x200000), section(".bss.nemo_frame_heap")));

uint8_t* get_free_ram_start(void) {
    return nemo_frame_heap;
}

uintptr_t nemo_heap_limit(void) {
    return (uintptr_t)nemo_frame_heap + NEMO_HEAP_BYTES;
}

// The end of the heap that a task's overflowing call chain cannot take: what
// interrupt chains, Support's own objects and the chain that ends a task which
// has used up the rest still draw on. A chain deep enough to need more is the
// task's own fault and ends the task (nemo_cps_starved_frame), not the machine.
#define NEMO_HEAP_RESERVE (2UL * 1024UL * 1024UL)
_Static_assert(NEMO_HEAP_RESERVE * 4 <= NEMO_HEAP_BYTES,
               "the heap reserve must be a small share of the heap");

// Set on a core while it allocates a heap frame for a task's chain, with
// interrupts masked, so that the allocator holds back NEMO_HEAP_RESERVE.
static volatile uint8_t nemo_chain_alloc[NEMO_NR_CPUS];

// The saved user context; Linux's pt_regs is its leading 320 bytes.
#define NEMO_USER_CONTEXT_SIZE 848U
// Which code path last filled this frame's register block, kept in the frame's
// unused tail (completion frames end at 48 + 848 + 32), so the origin of a
// context that reached EL0 is read rather than inferred.
#define NEMO_USER_FRAME_ORIGIN_OFFSET (NEMO_USER_CONTEXT_SIZE + 40U)
// Where a staged signal's pt_regs pointer and the trap id it was staged for
// live. They used to be per-core arrays, and arch_do_signal_or_restart has an
// exit that enqueues its own frame rather than tail-calling -- disassembled,
// `mov x0, x19; bl enqueue_task_global; ret` -- so the continuation that
// consumes the staging is dispatched from the global queue and can run on a
// core that never staged anything. The staging has to travel with the work,
// and the frame is the thing that travels.
#define NEMO_USER_FRAME_SIG_REGS_OFFSET (NEMO_USER_CONTEXT_SIZE + 48U)
enum nemo_user_process_state {
    NEMO_USER_PROCESS_FREE = 0,
    NEMO_USER_PROCESS_RESERVED = 1,
    NEMO_USER_PROCESS_RUNNABLE = 2,
    NEMO_USER_PROCESS_RUNNING = 3,
    NEMO_USER_PROCESS_EXITING = 4,
};

// How often the core that asked for an address-space switch was not the core
// that performed it. Zero would mean 2.53's hazard is unreachable in
// practice; anything else is the count of times a core would have been left
// claiming an mm it never installed.
static unsigned long nemo_mm_switch_migrated;

static unsigned int nemo_user_core_index(void) {
    return get_core_id();
}

static unsigned long nemo_lazy_dropped;
static unsigned long nemo_ring_pos;

// The address space each core has installed, as context_switch keeps it: a
// core holds an mm_count reference on the mm in its TTBR0 (mmgrab_lazy_tlb)
// and drops it when it installs another (mmdrop_lazy_tlb); without it an mm
// freed while cached has its address reused and a hit runs on freed page
// tables. Linux also writes TTBR0 itself (exec_mmap, kthread_use_mm), so a hit
// also requires the live register to match. mm_switch_pending is the in-flight
// claim of a core that has started a switch: no other may start there.
extern void __mmdrop(struct TaskFrame *frame);

static inline uint64_t nemo_read_ttbr0(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(v));
    return v;
}

static bool nemo_mm_installed_here(unsigned int core, void *mm) {
    if (nemo_core_of(core)->ctx.mm_switch_pending == mm) return true;
    return nemo_core_of(core)->ctx.user_mm == mm &&
           nemo_core_of(core)->ctx.installed_ttbr0 == nemo_read_ttbr0();
}

// Runs after check_and_switch_context, on whatever core actually wrote TTBR0
// -- the switch can yield and finish elsewhere. State 0 takes the reference
// and releases the previous one; state 1 is the return from __mmdrop when
// that was the last reference. The mm is at +48, the asking core at +56, the
// mm being released at +64.
static void nemo_record_mm_installed(struct TaskFrame *frame) {
    struct TaskFrame *parent = frame->parent_job;
    if (frame->state == 0) {
        void *mm = *(void **)((char *)frame + 48);
        unsigned int asked = (unsigned int)*(uint32_t *)((char *)frame + 56);
        unsigned int here = nemo_user_core_index();
        if (nemo_core_of(asked)->ctx.mm_switch_pending == mm)
            nemo_core_of(asked)->ctx.mm_switch_pending = NULL;
        if (asked != here) nemo_mm_switch_migrated++;
        __atomic_add_fetch((int32_t *)((char *)mm + NEMO_MM_COUNT_OFFSET), 1,
                           __ATOMIC_RELAXED);
        void *old = nemo_core_of(here)->ctx.user_mm;
        nemo_core_of(here)->ctx.user_mm = mm;
        nemo_core_of(here)->ctx.installed_ttbr0 = nemo_read_ttbr0();
        if (old && __atomic_sub_fetch((int32_t *)((char *)old +
                                                  NEMO_MM_COUNT_OFFSET),
                                      1, __ATOMIC_ACQ_REL) == 0) {
            struct TaskFrame *drop = nemo_call_frame(
                (const void *)__mmdrop,
                nemo_cps_frame_bytes((const void *)__mmdrop, 256), frame,
                frame->virtual_task_struct);
            if (!drop) {
                _printk_sync("[NEMO-FATAL] mm release: no frame for %p\n", old);
                for (;;) __asm__ volatile("wfe");
            }
            frame->state = 1;
            *(void **)((char *)drop + 48) = old;
            __attribute__((musttail)) return nemo_trampoline(drop);
        }
    }
    slab_free_frame(frame);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline(parent);
    }
}

extern char runqueues[];
extern unsigned long __per_cpu_offset[];
extern char init_task;

//===----------------------------------------------------------------------===//
// The run queue as Linux's own __schedule, try_to_wake_up and
// wake_up_new_task leave it.
//===----------------------------------------------------------------------===//

// Linux's policy code operates on the running task as a queued, current one
// (__sched_setscheduler, set_user_nice, the tick's update_curr), so the port
// does to the run queue what the core does, with Linux's functions, under the
// run-queue lock with interrupts masked: SWITCH_IN as move_queued_task and
// context_switch, SWITCH_OUT as __schedule, WAKE as try_to_wake_up, NEW as
// wake_up_new_task, DEAD as do_task_dead. Each is a CPS state machine whose
// Linux calls are child frames on this core; the frame's state is the step.
enum { NEMO_RQ_SWITCH_IN, NEMO_RQ_SWITCH_OUT, NEMO_RQ_WAKE, NEMO_RQ_NEW,
       NEMO_RQ_DEAD, NEMO_RQ_PSI_WAKE, NEMO_RQ_TICK };
// A SWITCH_OUT's want_block and result for a task throttled.
#define NEMO_RQ_THROTTLE 2u

// Pressure stall information. Linux keeps a task's PSI
// states in the scheduler core, which the event loop replaces, so its own
// equivalents call psi_task_change and psi_task_switch at a switch, a move to
// another CPU, a new task and a wake-up, under the run-queue lock of the
// task's CPU. AArch64 makes no tail call to a weak symbol, so a kernel without
// CONFIG_PSI (no NEMO_TSK_* in the offsets) gets a stand-in that nemo_psi_on
// keeps from being reached.
#ifdef NEMO_TSK_RUNNING
extern void psi_task_change(struct TaskFrame *frame);
extern void psi_task_switch(struct TaskFrame *frame);
extern int32_t psi_disabled;        /* a static_key_false: key.enabled first */
static inline bool nemo_psi_on(void) {
    return __atomic_load_n(&psi_disabled, __ATOMIC_RELAXED) <= 0;
}
#else
static void nemo_no_psi(struct TaskFrame *frame) { (void)frame; }
#define psi_task_change nemo_no_psi
#define psi_task_switch nemo_no_psi
static inline bool nemo_psi_on(void) { return false; }
#define NEMO_TSK_IOWAIT 0u
#define NEMO_TSK_MEMSTALL 0u
#define NEMO_TSK_RUNNING 0u
#define NEMO_TSK_MEMSTALL_RUNNING 0u
#define NEMO_TASK_PSI_FLAGS_OFFSET 0
#endif
// Where Linux wants the task placed next (task_struct.wake_cpu).
static inline unsigned int nemo_task_wake_cpu(void *t) {
    int32_t c = *(volatile int32_t *)((char *)t + NEMO_TASK_WAKE_CPU_OFFSET);
    if (c < 0 || c >= NEMO_NR_CPUS)
        c = *(volatile int32_t *)((char *)t + NEMO_TASK_TI_CPU_OFFSET);
    return (unsigned int)c;
}
static inline uint32_t nemo_psi_flags(void *t) {
    return *(volatile uint32_t *)((char *)t + NEMO_TASK_PSI_FLAGS_OFFSET);
}

// The event loop schedules. A runnable task is a frame in the
// event loop's queues and never on a Linux run queue (on_rq stays 0); the
// running task is rq->curr and cfs_rq->curr, off the tree; a blocked one is
// parked. So a switch does not enqueue or dequeue: dispatch set_next_task's
// the task, and leaving the CPU accounts it (its class's update_curr) and
// put_prev_task's it. A wake-up does not touch a run queue at all. 0 is the
// earlier engine, kept to compare against until this is accepted.
#ifndef NEMO_EVENT_SCHED
#define NEMO_EVENT_SCHED 1
#endif

struct nemo_rqop {
    struct TaskFrame h;
    uint32_t op;            /* NEMO_RQ_* */
    uint32_t core;          /* the CPU it runs on */
    void *task;             /* next, prev, the woken or the new task */
    char *rq;               /* the run queue locked */
    char *src;              /* SWITCH_IN: the run queue it moves from */
    struct TaskFrame *resume; /* SWITCH_IN: the frame to dispatch after */
    void *prev;             /* SWITCH_IN: the run queue's previous curr */
    uint64_t daif;
    uint32_t src_cpu;
    uint32_t want_block;    /* SWITCH_OUT, DEAD */
    uint32_t mask;          /* WAKE: try_to_wake_up's state */
    int32_t result;         /* SWITCH_OUT: blocked; WAKE: woken */
    uint32_t moved_curr;    /* SWITCH_IN: the task was src's curr */
    uint32_t migrated;
    uint32_t psi_moved;     /* SWITCH_IN: the PSI states it moved with */
    void *cb_rq;            /* balance callbacks spliced off rq, src */
    void *cb_src;
    const void *call_fn;    /* a call whose frame is on the heap */
    uint64_t call_a[3];
};


// A pick's virtual time for `ns` of running, ns * NICE_0_LOAD / weight, as a
// multiply by the reciprocal its pick kept, as __calc_delta takes it: the
// switch and wake-up paths divided by the weight about ten times a pipe
// round trip, where native Linux divides once.
static inline uint64_t nemo_pick_vns(const struct nemo_pick *p, uint64_t ns) {
    return (uint64_t)(((unsigned __int128)ns * p->vmul) >> 32);
}
static inline uint64_t nemo_runq_now(void);
static void nemo_note_pick(unsigned int core, void *next, void *idle);
static void nemo_note_block(unsigned int core, void *t);
static void nemo_group_leave(unsigned int core, void *t);

static inline char *nemo_cpu_rq(unsigned int cpu) {
    return runqueues + __per_cpu_offset[cpu];
}
#define NEMO_RQ_FIELD(rq, off) (*(void *volatile *)((rq) + (off)))
#define NEMO_TASK_U32(t, off) (*(volatile uint32_t *)((char *)(t) + (off)))
#define NEMO_TASK_I32(t, off) (*(volatile int32_t *)((char *)(t) + (off)))

static inline void *nemo_task_class_op(void *task, unsigned long off) {
    char *cls = *(char **)((char *)task + NEMO_TASK_SCHED_CLASS_OFFSET);
    return *(void **)(cls + off);
}

// Whether the run queue accounts this task: Linux's run queues exist
// (sched_init ran init_idle) and the task is not an idle task, which is
// never queued.
static inline int nemo_rq_tracks(unsigned int core, void *task) {
    if (!task || task == (void *)&init_task) return 0;
    if (NEMO_TASK_U32(task, NEMO_TASK_FLAGS_OFFSET) & NEMO_PF_IDLE) return 0;
    return NEMO_RQ_FIELD(nemo_cpu_rq(core), NEMO_RQ_IDLE_OFFSET) != NULL;
}

// The switch's accounting for a fair task, written here in native
// C with what fair.c's update_curr, put_prev_entity and set_next_entity
// write, when nothing rarer is involved; any other task's goes through its
// class's operations, as before. NEMO_SWITCH_ACCOUNTING 0 sends every task
// there.
#ifndef NEMO_SWITCH_ACCOUNTING
#define NEMO_SWITCH_ACCOUNTING 1
#endif
extern char fair_sched_class[];
extern int sched_smt_present;
extern unsigned int sysctl_sched_base_slice;
// resched_curr: both halves, as resched_curr and set_preempt_need_resched
// do. arm64 folds the request into the preempt count (preempt.need_resched,
// 0 when a reschedule is wanted), which should_resched() -- and so
// cond_resched() -- reads; need_resched() reads the TIF flag. Whether the
// task had been asked already.
static inline bool nemo_resched_task(void *task) {
    bool asked = __atomic_fetch_or((unsigned long *)((char *)task + NEMO_TASK_TI_FLAGS_OFFSET),
                                   1UL << NEMO_TIF_NEED_RESCHED, __ATOMIC_RELAXED) &
                 (1UL << NEMO_TIF_NEED_RESCHED);
    __atomic_store_n((uint32_t *)((char *)task + NEMO_TASK_TI_NEED_RESCHED_OFFSET), 0u,
                     __ATOMIC_RELAXED);
    return asked;
}

// clear_tsk_need_resched and clear_preempt_need_resched: the request taken,
// both its urgent and its lazy form. A lazy request left set (PREEMPT_LAZY's
// tick, resched_curr_lazy) is work on every return to EL0, which would call
// schedule() again without end.
static inline void nemo_clear_resched(void *task) {
    __atomic_fetch_and((unsigned long *)((char *)task + NEMO_TASK_TI_FLAGS_OFFSET),
                       ~((1UL << NEMO_TIF_NEED_RESCHED) | (1UL << NEMO_TIF_NEED_RESCHED_LAZY)),
                       __ATOMIC_RELAXED);
    __atomic_store_n((uint32_t *)((char *)task + NEMO_TASK_TI_NEED_RESCHED_OFFSET), 1u,
                     __ATOMIC_RELAXED);
}

#define NEMO_SE(t) ((char *)(t) + NEMO_TASK_SE_OFFSET)
#define NEMO_U64(p, off) (*(volatile uint64_t *)((char *)(p) + (off)))
#define NEMO_PTR(p, off) (*(char *volatile *)((char *)(p) + (off)))
#define NEMO_DL_SERVER_BIT 4
#define NEMO_DL_SERVER_ACTIVE_BIT 5

// Whether `t`'s accounting on `rq` is the case written here: a fair task in
// the root task group and the root cgroup, off Linux's tree, on a run
// queue with no bandwidth, no fair server running and no entity queued,
// schedstats off (the configuration). Everything update_curr does beyond
// the accounting written below is then a no-op, and the entity's own load
// is its hierarchical weight.
// The fair server's flags are a bitfield the offsets cannot name: the word
// after flags, bit 4 dl_server (set by dl_server_init) and bit 5 active.
static bool nemo_acct_native(char *rq, void *t) {
    if (!NEMO_SWITCH_ACCOUNTING ||
        NEMO_PTR(t, NEMO_TASK_SCHED_CLASS_OFFSET) != fair_sched_class)
        return false;
    char *se = NEMO_SE(t), *cfs = rq + NEMO_RQ_CFS_OFFSET;
    char *sig = NEMO_PTR(t, NEMO_TASK_SIGNAL_OFFSET);
    char *cset = NEMO_PTR(t, NEMO_TASK_CGROUPS_OFFSET);
    return NEMO_PTR(se, NEMO_SE_CFS_RQ_OFFSET) == cfs &&
           !*(volatile uint8_t *)(se + NEMO_SE_ON_RQ_OFFSET) &&
           !*(volatile int32_t *)(cfs + NEMO_CFS_RQ_RUNTIME_ENABLED_OFFSET) &&
           !NEMO_U64(cfs, NEMO_CFS_RQ_SUM_WEIGHT_OFFSET) &&
           (*(volatile uint32_t *)(rq + NEMO_RQ_FAIR_SERVER_OFFSET + NEMO_DL_BITS_OFFSET) &
            (1u << NEMO_DL_SERVER_BIT | 1u << NEMO_DL_SERVER_ACTIVE_BIT)) == 1u << NEMO_DL_SERVER_BIT &&
           sig &&
           cset && !NEMO_PTR(NEMO_PTR(cset, NEMO_CSS_SET_DFL_CGRP_OFFSET),
                             NEMO_CGROUP_SELF_PARENT_OFFSET);
}

// calc_delta_fair for a root entity: `ns` of running as virtual time at
// `weight`, ns * NICE_0_LOAD / weight, by the reciprocal as __calc_delta takes
// it. Linux 7.x reads the entity's h_load, which only an enqueue through
// Linux's own tree sets, so an entity that never takes that path has
// none and its virtual time would stand still.
static inline uint64_t nemo_vdelta(uint64_t ns, uint64_t weight) {
    if (weight == NEMO_NICE_0_LOAD_VALUE) return ns;
    uint64_t vmul = ((uint64_t)NEMO_NICE_0_LOAD_VALUE << 32) / weight;
    return (uint64_t)(((unsigned __int128)ns * vmul) >> 32);
}

// update_curr for that case: update_se's runtime, the thread group's CPU
// timer clock when one runs (account_group_exec_runtime) and cpuacct's
// charge, the vruntime at the entity's weight, update_deadline, and the
// reschedule request resched_curr_lazy makes of the run queue's curr on this
// CPU.
static void nemo_acct_update_curr(char *rq, void *t) {
    char *se = NEMO_SE(t), *cfs = rq + NEMO_RQ_CFS_OFFSET;
    if (NEMO_PTR(cfs, NEMO_CFS_RQ_CURR_OFFSET) != se) return;
    uint64_t now = NEMO_U64(rq, NEMO_RQ_CLOCK_TASK_OFFSET);
    int64_t delta = (int64_t)(now - NEMO_U64(se, NEMO_SE_EXEC_START_OFFSET));
    if (delta <= 0) return;
    NEMO_U64(se, NEMO_SE_EXEC_START_OFFSET) = now;
    NEMO_U64(se, NEMO_SE_SUM_EXEC_OFFSET) += (uint64_t)delta;
    char *sig = NEMO_PTR(t, NEMO_TASK_SIGNAL_OFFSET);
    if (*(volatile uint32_t *)(sig + NEMO_SIGNAL_TIMERS_ACTIVE_OFFSET) &&
        NEMO_PTR(t, NEMO_TASK_SIGHAND_OFFSET))
        __atomic_fetch_add((uint64_t *)(sig + NEMO_SIGNAL_CPUTIMER_EXEC_OFFSET),
                           (uint64_t)delta, __ATOMIC_RELAXED);
    unsigned int cpu = *(const uint32_t *)((char *)t + NEMO_TASK_TI_CPU_OFFSET);
    for (char *css = NEMO_PTR(NEMO_PTR(t, NEMO_TASK_CGROUPS_OFFSET), NEMO_CSS_SET_CPUACCT_OFFSET);
         css; css = NEMO_PTR(css, NEMO_CSS_PARENT_OFFSET))
        NEMO_U64(NEMO_PTR(css, NEMO_CPUACCT_CPUUSAGE_OFFSET), __per_cpu_offset[cpu]) +=
            (uint64_t)delta;
    uint64_t weight = NEMO_U64(se, NEMO_SE_LOAD_WEIGHT_OFFSET);
    uint64_t vr = NEMO_U64(se, NEMO_SE_VRUNTIME_OFFSET) + nemo_vdelta((uint64_t)delta, weight);
    NEMO_U64(se, NEMO_SE_VRUNTIME_OFFSET) = vr;
    bool resched = (int64_t)(vr - NEMO_U64(se, NEMO_SE_DEADLINE_OFFSET)) >= 0;
    if (resched) {
        if (!*(volatile uint8_t *)(se + NEMO_SE_CUSTOM_SLICE_OFFSET))
            NEMO_U64(se, NEMO_SE_SLICE_OFFSET) = sysctl_sched_base_slice;
        NEMO_U64(se, NEMO_SE_DEADLINE_OFFSET) =
            vr + nemo_vdelta(NEMO_U64(se, NEMO_SE_SLICE_OFFSET), weight);
    }
    if (*(volatile uint32_t *)(cfs + NEMO_CFS_RQ_NR_QUEUED_OFFSET) == 1) return;
    if (!resched && (int64_t)(vr - NEMO_U64(se, NEMO_SE_VPROT_OFFSET)) < 0) return;
    void *curr = NEMO_RQ_FIELD(rq, NEMO_RQ_CURR_OFFSET);
    if (curr) nemo_resched_task(curr);
    if (NEMO_PTR(cfs, NEMO_CFS_RQ_NEXT_OFFSET) == se) NEMO_PTR(cfs, NEMO_CFS_RQ_NEXT_OFFSET) = NULL;
}

// put_prev_entity for that case, off the tree with no bandwidth. 7.x keeps
// the running entity twice, curr (put_prev_task_fair) and h_curr
// (put_prev_entity), and warns when the second is not the entity put back:
// both are cleared, so the other path's put_prev finds what its set_next left.
static void nemo_acct_put_prev(char *rq, void *t) {
    (void)t;
    NEMO_PTR(rq + NEMO_RQ_CFS_OFFSET, NEMO_CFS_RQ_CURR_OFFSET) = NULL;
#ifdef NEMO_CFS_RQ_H_CURR_OFFSET
    NEMO_PTR(rq + NEMO_RQ_CFS_OFFSET, NEMO_CFS_RQ_H_CURR_OFFSET) = NULL;
#endif
}

// set_next_task_fair for that case: set_next_entity's clear_buddies, its
// start time and curr (and 7.x's h_curr), and the runtime its slice is
// measured from.
static void nemo_acct_set_next(char *rq, void *t) {
    char *se = NEMO_SE(t), *cfs = rq + NEMO_RQ_CFS_OFFSET;
    if (NEMO_PTR(cfs, NEMO_CFS_RQ_NEXT_OFFSET) == se) NEMO_PTR(cfs, NEMO_CFS_RQ_NEXT_OFFSET) = NULL;
    NEMO_U64(se, NEMO_SE_EXEC_START_OFFSET) = NEMO_U64(rq, NEMO_RQ_CLOCK_TASK_OFFSET);
    NEMO_PTR(cfs, NEMO_CFS_RQ_CURR_OFFSET) = se;
#ifdef NEMO_CFS_RQ_H_CURR_OFFSET
    NEMO_PTR(cfs, NEMO_CFS_RQ_H_CURR_OFFSET) = se;
#endif
    NEMO_U64(se, NEMO_SE_PREV_SUM_EXEC_OFFSET) = NEMO_U64(se, NEMO_SE_SUM_EXEC_OFFSET);
}

// set_next_task_idle without SMT: the idle task's start time.
static bool nemo_acct_set_next_idle(char *rq, void *idle) {
    if (!NEMO_SWITCH_ACCOUNTING || __atomic_load_n(&sched_smt_present, __ATOMIC_RELAXED))
        return false;
    NEMO_U64(NEMO_SE(idle), NEMO_SE_EXEC_START_OFFSET) = NEMO_U64(rq, NEMO_RQ_CLOCK_TASK_OFFSET);
    return true;
}

// set_next for the task a core switches to, written here when it is the
// case above or the idle task; whether it was.
static bool nemo_acct_switch_to(char *rq, void *next) {
    if (next == NEMO_RQ_FIELD(rq, NEMO_RQ_IDLE_OFFSET)) return nemo_acct_set_next_idle(rq, next);
    if (!nemo_acct_native(rq, next)) return false;
    nemo_acct_set_next(rq, next);
    return true;
}

static void nemo_dispatch_cps_frame_in_context(struct TaskFrame *frame);
static struct TaskFrame *nemo_switch_take_next(unsigned int core, void *prev,
                                               const uint64_t *self_key);
static inline uint64_t nemo_task_vkey(void *t);
static inline uint64_t *nemo_task_vkey_offset(void *t);
static inline uint64_t *nemo_task_vlag_state(void *t);
static int64_t nemo_moving_lag(unsigned int core, void *t, bool queued);
static uint64_t nemo_key_at_lag(void *t, unsigned int core, int64_t lag);
static inline bool nemo_task_grouped(void *t);
// What a fair task's thread.cpu_context.x23 holds (x24): a lag, nothing (a
// task never placed), or nothing since it was placed and has not blocked.
#define NEMO_VLAG_NEW    0u
#define NEMO_VLAG_BLOCKED 1u
#define NEMO_VLAG_PLACED 2u
static struct TaskFrame *nemo_unpark_continuation(void *task);
extern void nemo_el0_start_child(void *task);
static void nemo_finish_dead_task(void *task);
static int nemo_signal_pending_state(uint32_t state, void *task);

// A frame for a call Support makes from `below`, the lowest live frame of
// its chain, for the same task: under it on the task's stack when `below`
// is there and the frame fits above the margin, as the pass places a
// transformed function's callee; otherwise on the heap.
// Freeing either is slab_free_frame.
#define NEMO_STACK_MARGIN 256UL
// `below` is on its task's stack when its on_stack says so, and the stack is
// THREAD_SIZE-aligned, so its offset in it is its address modulo
// THREAD_SIZE: the pass's own test. A slab frame's header is zeroed, so its
// on_stack is 0.
static inline void *nemo_frame_below_inline(const struct TaskFrame *below,
                                            unsigned long size) {
    if (below && below->on_stack) {
        uintptr_t off = (uintptr_t)below & (NEMO_THREAD_SIZE - 1UL);
        size = (size + 15) & ~15UL;
        if (off >= size + NEMO_STACK_MARGIN) {
            struct TaskFrame *f =
                (struct TaskFrame *)(((uintptr_t)below - size) & ~(uintptr_t)15);
            f->on_stack = 1;
            return f;
        }
    }
    return slab_alloc_frame(size);
}

void *nemo_frame_below(const struct TaskFrame *below, unsigned long size) {
    return nemo_frame_below_inline(below, size);
}

// A transformed function returns by entering its parent's handler directly
// and does not test where its own frame is, so a heap frame
// for one has a bridge for its parent -- a small frame after it in the same
// allocation -- whose handler frees the frame and resumes the real parent with
// the result. A frame for Support's own functions, which free their frames and
// resume their callers themselves, has its real parent. `parent` may be NULL
// for a chain's first frame; its bridge then ends the chain.
#define NEMO_BRIDGE_BYTES 64UL
// A bridge's last eight bytes: the bytes of frames its chain has taken beyond
// its task's stack (nemo_chain_weight).
#define NEMO_BRIDGE_WEIGHT 56UL
void nemo_cps_bridge(struct TaskFrame *bridge, int64_t r0);

void nemo_segment_bridge(struct TaskFrame *bridge, int64_t r0);
static inline struct TaskFrame *nemo_frame_parent(const struct TaskFrame *f) {
    struct TaskFrame *p = f->parent_job;
    if (p && (p->handler == (void (*)(void *))nemo_cps_bridge ||
              p->handler == (void (*)(void *))nemo_segment_bridge))
        p = p->parent_job;
    return p;
}

struct TaskFrame *nemo_call_frame(const void *handler, unsigned long size,
                                  struct TaskFrame *parent, void *task) {
    size = (size + 15UL) & ~15UL;
    int bridged = nemo_cps_frame_bytes_inline(handler, 0) != 0;
    struct TaskFrame *f =
        slab_alloc_frame(bridged ? size + NEMO_BRIDGE_BYTES : size);
    if (!f) return NULL;
    f->handler = (void (*)(void *))handler;
    f->state = 0;
    f->on_stack = 0;
    f->virtual_task_struct = task;
    f->yield_val = 0;
    if (!bridged) {
        f->parent_job = parent;
        return f;
    }
    struct TaskFrame *b = (struct TaskFrame *)((char *)f + size);
    b->handler = (void (*)(void *))nemo_cps_bridge;
    b->parent_job = parent;
    b->state = 0;
    b->on_stack = 0;
    b->virtual_task_struct = task;
    b->yield_val = 0;
    *(struct TaskFrame **)((char *)b + sizeof(struct TaskFrame)) = f;
    *(unsigned long *)((char *)b + NEMO_BRIDGE_WEIGHT) = 0;
    f->parent_job = b;
    return f;
}

// The same under `below`, the lowest live frame of its chain, when it is on
// its task's stack and the frame fits (nemo_frame_below); a frame there is
// popped by the return and needs no bridge.
struct TaskFrame *nemo_call_frame_below(const struct TaskFrame *below,
                                        const void *handler, unsigned long size,
                                        struct TaskFrame *parent) {
    void *task = below ? below->virtual_task_struct : NULL;
    if (below && below->on_stack) {
        uintptr_t off = (uintptr_t)below & (NEMO_THREAD_SIZE - 1UL);
        unsigned long need = (size + 15UL) & ~15UL;
        if (off >= need + NEMO_STACK_MARGIN) {
            struct TaskFrame *f = (struct TaskFrame *)
                (((uintptr_t)below - need) & ~(uintptr_t)15);
            f->handler = (void (*)(void *))handler;
            f->parent_job = parent;
            f->state = 0;
            f->on_stack = 1;
            f->virtual_task_struct = task;
            f->yield_val = 0;
            return f;
        }
    }
    return nemo_call_frame(handler, size, parent, task);
}

// Stack segments. A call whose caller is on its task's stack, with no room
// below it, took a slab frame, and so did every call under it: a socket round
// trip on an 8 KB stack took sixteen. It takes a segment instead, a
// THREAD_SIZE-aligned block the pass pushes into as into the stack (its room
// test is the address modulo THREAD_SIZE), with a bridge at the top that gives
// it back when the frame under it returns. A segment's task is kept: one that
// dies inside it (do_task_dead) gives it back too. With none left, the slab.
#ifndef NEMO_SEGMENTS
#define NEMO_SEGMENTS 256
#endif
#define NEMO_SEGMENT_BATCH 8
// Segments in the depot that only an interrupt's chain may take: a task's
// chain that outgrows its stack stops at this many, and takes heap frames.
#define NEMO_SEGMENT_FLOOR 16u
_Static_assert(NEMO_SEGMENTS >= 4 * NEMO_SEGMENT_FLOOR,
               "the depot must be much larger than its interrupt floor");
static char nemo_segment_pool[NEMO_SEGMENTS][NEMO_THREAD_SIZE]
    __attribute__((aligned(NEMO_THREAD_SIZE)));
static void *nemo_segment_owner[NEMO_SEGMENTS];
static uint16_t nemo_segment_depot[NEMO_SEGMENTS];
static unsigned int nemo_segment_depot_n;
static bool nemo_segment_ready;
static volatile uint32_t nemo_segment_lock;
unsigned long nemo_segments_short;

// Whether `f` lies in a stack segment.
static bool nemo_in_segment(uintptr_t f) {
    return f >= (uintptr_t)nemo_segment_pool &&
           f + 16 <= (uintptr_t)nemo_segment_pool + sizeof(nemo_segment_pool);
}

// The depot's lock, taken only to refill or drain a core's cache, with
// interrupts already masked by the caller.
static void nemo_segment_depot_lock(void) {
    while (__atomic_exchange_n(&nemo_segment_lock, 1u, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&nemo_segment_lock, __ATOMIC_RELAXED)) __asm__ volatile("yield");
    if (!nemo_segment_ready) {
        for (unsigned int i = 0; i < NEMO_SEGMENTS; ++i) nemo_segment_depot[i] = (uint16_t)i;
        nemo_segment_depot_n = NEMO_SEGMENTS;
        __atomic_store_n(&nemo_segment_ready, true, __ATOMIC_RELEASE);
    }
}
static void nemo_segment_depot_unlock(void) {
    __atomic_store_n(&nemo_segment_lock, 0u, __ATOMIC_RELEASE);
}

// Segments out of the depot -- in use or in a core's cache -- reported as
// the frame heap is, when a cache refills: a counter kept at every take and
// give-back is one cache line all cores write at every interrupt (hackbench's
// sockets 17% slower).
static unsigned int nemo_segments_reported = 32;
static void nemo_segment_note_out(unsigned int out) {
    if (out < nemo_segments_reported) return;
    nemo_segments_reported = out * 2;
    _printk_sync("[NEMO-ARENA] stack segments: %u out of the depot of %u\n", out, NEMO_SEGMENTS);
}

// A segment from this core's cache, refilled from the depot when empty; -1
// when there is none. `overflow` is a task's chain growing past its stack: it
// leaves the depot's last NEMO_SEGMENT_FLOOR to interrupts, which pass false.
// Interrupts masked: the cache is this core's alone.
static int nemo_segment_take(void *task, bool overflow) {
    uint64_t daif = nemo_irq_save();
    struct nemo_segment_cache *c = &nemo_this_core()->segments;
    if (!c->n) {
        unsigned int floor = overflow ? NEMO_SEGMENT_FLOOR : 0u;
        nemo_segment_depot_lock();
        while (c->n < NEMO_SEGMENT_BATCH && nemo_segment_depot_n > floor)
            c->idx[c->n++] = nemo_segment_depot[--nemo_segment_depot_n];
        nemo_segment_note_out(NEMO_SEGMENTS - nemo_segment_depot_n);
        nemo_segment_depot_unlock();
    }
    int i = c->n ? c->idx[--c->n] : -1;
    if (i >= 0) nemo_segment_owner[i] = task;
    nemo_irq_restore(daif);
    return i;
}

// A segment back to this core's cache, half of a full one to the depot.
static void nemo_segment_put(unsigned int i) {
    uint64_t daif = nemo_irq_save();
    nemo_segment_owner[i] = NULL;
    struct nemo_segment_cache *c = &nemo_this_core()->segments;
    if (c->n == NEMO_SEGMENT_CACHE) {
        nemo_segment_depot_lock();
        while (c->n > NEMO_SEGMENT_CACHE - NEMO_SEGMENT_BATCH)
            nemo_segment_depot[nemo_segment_depot_n++] = c->idx[--c->n];
        nemo_segment_depot_unlock();
    }
    c->idx[c->n++] = (uint16_t)i;
    nemo_irq_restore(daif);
}

void nemo_segment_bridge(struct TaskFrame *bridge, int64_t r0);

// A frame for `callee` at the top of a free segment, under its bridge; NULL
// when none is free or the frame would not fit one.
static struct TaskFrame *nemo_segment_frame(const void *callee, unsigned long size,
                                            struct TaskFrame *parent, void *task,
                                            unsigned long weight) {
    size = (size + 15UL) & ~15UL;
    if (size + NEMO_BRIDGE_BYTES + NEMO_STACK_MARGIN > NEMO_THREAD_SIZE) return NULL;
    int i = nemo_segment_take(task, true);
    if (i < 0) {
        nemo_segments_short++;
        return NULL;
    }
    struct TaskFrame *b = (struct TaskFrame *)
        (nemo_segment_pool[i] + NEMO_THREAD_SIZE - NEMO_BRIDGE_BYTES);
    b->handler = (void (*)(void *))nemo_segment_bridge;
    b->parent_job = parent;
    b->state = 0;
    b->on_stack = 1;
    b->virtual_task_struct = task;
    b->yield_val = 0;
    *(uintptr_t *)((char *)b + sizeof(struct TaskFrame)) = (uintptr_t)i;
    *(unsigned long *)((char *)b + NEMO_BRIDGE_WEIGHT) = weight + NEMO_THREAD_SIZE;
    struct TaskFrame *f = (struct TaskFrame *)(((uintptr_t)b - size) & ~(uintptr_t)15);
    f->handler = (void (*)(void *))callee;
    f->parent_job = b;
    f->state = 0;
    f->on_stack = 1;
    f->virtual_task_struct = task;
    f->yield_val = 0;
    return f;
}

// Segments a core's cache keeps for interrupts and for chains that outgrow
// their stack: a trap takes one only above this, so tasks blocked in their
// syscalls cannot leave interrupts the slab.
#define NEMO_SEGMENT_TRAP_RESERVE 4u

static uintptr_t nemo_segment_top(unsigned int i) {
    return (uintptr_t)(nemo_segment_pool[i] + NEMO_THREAD_SIZE);
}

// A trap's segment from this core's cache above its reserve, refilled only
// when the depot's lock is free; 0 when there is none to spare.
static __attribute__((noinline)) uintptr_t nemo_trap_segment_from_cache(void) {
    struct nemo_segment_cache *c = &nemo_this_core()->segments;
    if (c->n <= NEMO_SEGMENT_TRAP_RESERVE) {
        if (!__atomic_load_n(&nemo_segment_ready, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&nemo_segment_depot_n, __ATOMIC_RELAXED) ||
            __atomic_exchange_n(&nemo_segment_lock, 1u, __ATOMIC_ACQUIRE))
            return 0;
        while (c->n < NEMO_SEGMENT_BATCH + NEMO_SEGMENT_TRAP_RESERVE && nemo_segment_depot_n)
            c->idx[c->n++] = nemo_segment_depot[--nemo_segment_depot_n];
        nemo_segment_note_out(NEMO_SEGMENTS - nemo_segment_depot_n);
        nemo_segment_depot_unlock();
        if (c->n <= NEMO_SEGMENT_TRAP_RESERVE) return 0;
    }
    return nemo_segment_top(c->idx[--c->n]);
}

// The top of a segment for a trap's chain (nemo_el0_trap): a task's stack is
// vmalloc'd 4 KB pages, and under HVF a chain's frames there cost fork 17%
// and a pipe round trip 10% more than in this block-mapped pool. The one
// this core keeps for its traps, else one from its cache; 0 leaves the trap
// on its task's stack. Owned through the trap's return frame, not
// nemo_segment_owner. Interrupts are masked (the EL0 vectors).
uintptr_t nemo_trap_segment_take(void) {
    struct nemo_segment_cache *c = &nemo_this_core()->segments;
    uintptr_t top = c->trap;
    if (!top) return nemo_trap_segment_from_cache();
    c->trap = 0;
    return top;
}

// A trap's segment back, kept for this core's next trap when it has none.
// Neither an interrupt nor another core touches the kept one: only this
// core's traps from EL0 take it.
void nemo_trap_segment_put(uintptr_t top) {
    struct nemo_segment_cache *c = &nemo_this_core()->segments;
    if (!c->trap) c->trap = top;
    else nemo_segment_put((unsigned int)((top - 1 - (uintptr_t)nemo_segment_pool) / NEMO_THREAD_SIZE));
}

// The frame under a segment's bridge has returned: the segment goes back,
// and the real parent resumes with the result.
void nemo_segment_bridge(struct TaskFrame *bridge, int64_t r0) {
    struct TaskFrame *parent = bridge->parent_job;
    nemo_segment_put((unsigned int)*(uintptr_t *)((char *)bridge + sizeof(struct TaskFrame)));
    if (parent) {
        parent->yield_val = r0;
        __attribute__((musttail)) return NEMO_TAIL_FRAME_ONLY(nemo_trampoline, parent);
    }
}

// The segments a dead task's chain still held. Its chain runs nowhere now,
// so nothing else gives them back.
static void nemo_segments_release_task(void *task) {
    if (!__atomic_load_n(&nemo_segment_ready, __ATOMIC_ACQUIRE)) return;
    for (unsigned int i = 0; i < NEMO_SEGMENTS; ++i)
        if (__atomic_load_n(&nemo_segment_owner[i], __ATOMIC_RELAXED) == task)
            nemo_segment_put(i);
}

static void nemo_irq_sequence(struct TaskFrame *frame);
extern void make_task_dead(struct TaskFrame *frame);

// What one task's call chain may take beyond its own stack, in segments and
// heap frames together. The allocator keeps a freed frame for its own size
// class, so a chain that used the heap up would leave nothing for any other
// size; stopped here, it leaves the rest of the heap whole for every class.
#define NEMO_CHAIN_BUDGET (NEMO_HEAP_BYTES / 2)

// The bytes of overflow frames in the chain `parent` is in, kept in the bridge
// of its nearest overflow frame; 0 for a chain still on its task's stack, one
// in an interrupt's or a trap's segment, and Support's own frames.
static unsigned long nemo_chain_weight(const struct TaskFrame *parent, void *task) {
    const struct TaskFrame *bridge;
    if (!parent) return 0;
    if (!parent->on_stack) {
        bridge = parent->parent_job;
        if (!bridge || bridge->handler != (void (*)(void *))nemo_cps_bridge) return 0;
    } else if (nemo_in_segment((uintptr_t)parent)) {
        unsigned int i = (unsigned int)(((uintptr_t)parent - (uintptr_t)nemo_segment_pool) /
                                        NEMO_THREAD_SIZE);
        if (nemo_segment_owner[i] != task) return 0;
        bridge = (const struct TaskFrame *)
            (nemo_segment_pool[i] + NEMO_THREAD_SIZE - NEMO_BRIDGE_BYTES);
    } else {
        return 0;
    }
    return *(const unsigned long *)((const char *)bridge + NEMO_BRIDGE_WEIGHT);
}

// A heap frame for a task's chain, which may not take the heap's reserve.
// Interrupts are masked while the flag is up, or an interrupt arriving on this
// core would be held to the task chains' limit too.
static struct TaskFrame *nemo_call_frame_chain(const void *handler, unsigned long size,
                                               struct TaskFrame *parent, void *task) {
    unsigned int core = get_core_id();
    uint64_t daif = nemo_irq_save();
    nemo_chain_alloc[core] = 1;
    struct TaskFrame *f = nemo_call_frame(handler, size, parent, task);
    nemo_chain_alloc[core] = 0;
    nemo_irq_restore(daif);
    return f;
}

// Walks the chain `f` is in, counting its frames in *depth, and says whether it
// belongs to an interrupt or to the call that is ending a starved task: the two
// that may take the reserve. Walked only when a frame was refused, so ordinary
// operation does not pay for it.
static bool nemo_chain_walk(const struct TaskFrame *f, unsigned long *depth) {
    bool reserve = false;
    unsigned long n = 0;
    for (; f; f = nemo_frame_parent(f), ++n)
        if (f->handler == (void (*)(void *))nemo_irq_sequence ||
            f->handler == (void (*)(void *))make_task_dead)
            reserve = true;
    *depth = n;
    return reserve;
}

static bool nemo_chain_holds_reserve(const struct TaskFrame *f) {
    unsigned long depth;
    return nemo_chain_walk(f, &depth);
}

// The pass's heap frames (nemo_cps_heap_call, nemo_cps_alloc_resume, and a
// call that allocates natively): the caller's task, the caller as parent. A
// caller on its task's stack had no room: the frame goes in a segment. The
// callee's stamp may ask for more than the caller sized from the prototype:
// an indirect call, or a loadable module's call into the kernel.
void *nemo_cps_heap_frame(unsigned long size, struct TaskFrame *parent,
                          const void *callee) {
    size = nemo_cps_frame_bytes_inline(callee, size);
    void *task = parent ? parent->virtual_task_struct : NULL;
    unsigned long weight = nemo_chain_weight(parent, task);
    if (weight >= NEMO_CHAIN_BUDGET) return NULL;
    if (parent && parent->on_stack && nemo_cps_frame_bytes_inline(callee, 0)) {
        struct TaskFrame *f = nemo_segment_frame(callee, size, parent, task, weight);
        if (f) return f;
    }
    struct TaskFrame *f = nemo_call_frame_chain(callee, size, parent, task);
    if (!f && nemo_chain_holds_reserve(parent))
        f = nemo_call_frame(callee, size, parent, task);
    struct TaskFrame *bridge = f ? (struct TaskFrame *)f->parent_job : NULL;
    if (bridge && bridge->handler == (void (*)(void *))nemo_cps_bridge)
        *(unsigned long *)((char *)bridge + NEMO_BRIDGE_WEIGHT) =
            weight + size + NEMO_BRIDGE_BYTES;
    return f;
}

// The frame that ends the task whose call chain has outgrown its budget,
// entered by the stub that found no frame for it: Linux's own
// make_task_dead(SIGKILL), as a call from the frame that wanted one, so the
// chain's frames and segments come back through do_task_dead as for any task
// that dies in a deep call. NULL means retry, as before: the chain is within
// its budget and the heap is short for another reason, or it holds the reserve.
struct TaskFrame *nemo_cps_starved_frame(struct TaskFrame *caller) {
    void *task = caller->virtual_task_struct;
    if (!task) return NULL;
    unsigned long weight = nemo_chain_weight(caller, task);
    unsigned long depth;
    if (weight < NEMO_CHAIN_BUDGET || nemo_chain_walk(caller, &depth)) return NULL;
    struct TaskFrame *kill = nemo_call_frame(
        (const void *)make_task_dead,
        nemo_cps_frame_bytes_inline((const void *)make_task_dead, 256), caller, task);
    if (!kill) return NULL;
    *(uint64_t *)((char *)kill + 48) = NEMO_SIGKILL;
    _printk_sync("[NEMO-ARENA] frame heap exhausted: ending pid %d (%.16s), "
                 "whose call chain held %lu KiB of frames\n",
                 *(int *)((char *)task + NEMO_TASK_PID_OFFSET),
                 (const char *)task + NEMO_TASK_COMM_OFFSET, weight >> 10);
    return kill;
}

// The bridge: the frame it follows has returned into it, with the result in
// r0. The real parent is resumed through the trampoline, which
// gives it the result from its yield_val.
void nemo_cps_bridge(struct TaskFrame *bridge, int64_t r0) {
    struct TaskFrame *parent = bridge->parent_job;
    struct TaskFrame *f =
        *(struct TaskFrame **)((char *)bridge + sizeof(struct TaskFrame));
    int64_t result = r0;
    slab_free_frame(f);
    if (parent) {
        parent->yield_val = result;
        __attribute__((musttail)) return NEMO_TAIL_FRAME_ONLY(nemo_trampoline, parent);
    }
}

// The steps of a run-queue operation, each a function with the CPS prototype.
// A step that calls Linux makes the op's handler the step after it, so the
// call's return enters that step directly with its result in r0 rather than
// re-entering one function that decodes its state again.
// They sit in .text.nemo_rqop, which
// the linker script bounds, so that nemo_trampoline knows an op by its handler.
#define NEMO_RQ_STEP(name)                                                    \
    __attribute__((section(".text.nemo_rqop"), noinline)) static void name(  \
        struct TaskFrame *frame, int64_t r0,                                  \
        __attribute__((unused)) uint64_t x2, __attribute__((unused)) uint64_t x3, \
        __attribute__((unused)) uint64_t x4, __attribute__((unused)) uint64_t x5, \
        __attribute__((unused)) uint64_t x6, __attribute__((unused)) uint64_t x7)
typedef void nemo_rq_step_fn(struct TaskFrame *, int64_t, uint64_t, uint64_t,
                             uint64_t, uint64_t, uint64_t, uint64_t);
// One step going on to the next without a call: r0 is what the next one
// reads as the result of a call it did not make.
// The registers the step does not use are passed on as they are: constants
// would have to be made, and the callee ignores them.
#define NEMO_RQ_NEXT(next, r)                                                 \
    __attribute__((musttail)) return next(frame, (int64_t)(r), x2, x3, x4, x5, x6, x7)

extern char __nemo_rqop_text_start[], __nemo_rqop_text_end[];
static inline int nemo_is_rqop_frame(const struct TaskFrame *frame) {
    uintptr_t h = (uintptr_t)frame->handler;
    return h >= (uintptr_t)__nemo_rqop_text_start &&
           h < (uintptr_t)__nemo_rqop_text_end;
}

NEMO_RQ_STEP(nemo_rq_call_heap);

// The frame a function called here needs, from the pass's stamp; 0 for one
// without it. Every function these operations call is Linux's -- a named
// scheduler function or one of a sched_class's -- so it lies in the kernel's
// text and the eight bytes before it can be read without
// nemo_cps_frame_bytes' bounds.
static inline unsigned long nemo_rq_frame_bytes(const void *fn) {
    uint64_t stamp = *(const uint64_t *)((const char *)fn - 8);
    return (uint32_t)(stamp >> 32) == NEMO_CPS_FRAME_STAMP ? (uint32_t)stamp : 0;
}

// Call Linux's fn(a0, a1, a2) as a child and come back to `next`, entered
// directly since the child is this op's task's. The child goes under the op
// when the op is on its task's stack and it fits (its address modulo
// THREAD_SIZE, the pass's own test), on the heap otherwise (nemo_rq_call_heap).
// A transformed function (it carries the pass's stamp) takes its arguments in
// registers; anything else from eight-byte slots at +48, the layout the pass
// gives a call with pointers first and at most one int or bool last.
#define NEMO_RQ_CALL(op, next, fn, a0, a1, a2) do {                           \
    const void *fn_ = (const void *)(fn);                                     \
    uint64_t b0_ = (uint64_t)(uintptr_t)(a0), b1_ = (uint64_t)(uintptr_t)(a1), \
             b2_ = (uint64_t)(uintptr_t)(a2);                                 \
    unsigned long need_ = nemo_rq_frame_bytes(fn_);                           \
    unsigned long size_ = ((need_ ? need_ : 256UL) + 15UL) & ~15UL;           \
    (op)->h.handler = (void (*)(void *))(next);                               \
    if (!(op)->h.on_stack ||                                                  \
        ((uintptr_t)(op) & (NEMO_THREAD_SIZE - 1UL)) <                        \
            size_ + NEMO_STACK_MARGIN) {                                      \
        (op)->call_fn = fn_;                                                  \
        (op)->call_a[0] = b0_;                                                \
        (op)->call_a[1] = b1_;                                                \
        (op)->call_a[2] = b2_;                                                \
        NEMO_RQ_NEXT(nemo_rq_call_heap, 0);                                   \
    }                                                                         \
    struct TaskFrame *c_ = (struct TaskFrame *)((uintptr_t)(op) - size_);     \
    c_->handler = (void (*)(void *))fn_;                                      \
    c_->parent_job = &(op)->h;                                                \
    c_->on_stack = 1;                                                         \
    c_->virtual_task_struct = (op)->h.virtual_task_struct;                    \
    if (need_) {                                                              \
        c_->state = -1;                                                       \
        __attribute__((musttail)) return                                      \
            ((nemo_rq_step_fn *)fn_)(c_, (int64_t)b0_, b1_, b2_, x4, x5, x6, x7); \
    }                                                                         \
    c_->state = 0;                                                            \
    c_->yield_val = 0;                                                        \
    *(uint64_t *)((char *)c_ + 48) = b0_;                                     \
    *(uint64_t *)((char *)c_ + 56) = b1_;                                     \
    *(uint64_t *)((char *)c_ + 64) = b2_;                                     \
    __attribute__((musttail)) return                                          \
        ((nemo_rq_step_fn *)fn_)(c_, r0, x2, x3, x4, x5, x6, x7);             \
} while (0)

// Calls of one and two arguments: the registers after them are passed on as
// they are.
// A step's raw_spin_rq_unlock, done here, and the step after it.
#define NEMO_RQ_UNLOCK_NEXT(rq, next) do {                                    \
        nemo_rq_unlock_fast(rq);                                              \
        NEMO_RQ_NEXT(next, 0);                                                \
    } while (0)
#define NEMO_RQ_CALL1(op, next, fn, a0) NEMO_RQ_CALL(op, next, fn, a0, x2, x3)
#define NEMO_RQ_CALL2(op, next, fn, a0, a1) NEMO_RQ_CALL(op, next, fn, a0, a1, x3)

// The rare case of NEMO_RQ_CALL: a heap frame, which its bridge frees
// (nemo_call_frame) before resuming the op through the trampoline with the
// result in r0.
NEMO_RQ_STEP(nemo_rq_call_heap) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    const void *fn = op->call_fn;
    unsigned long need = nemo_rq_frame_bytes(fn);
    struct TaskFrame *c = nemo_call_frame(fn, need ? need : 256UL, &op->h,
                                          op->h.virtual_task_struct);
    if (!c) {
        _printk_sync("[NEMO-FATAL] run-queue op %u: no frame\n", op->op);
        for (;;) __asm__ volatile("wfe");
    }
    if (need) {
        c->state = -1;
        __attribute__((musttail)) return ((nemo_rq_step_fn *)fn)(
            c, (int64_t)op->call_a[0], op->call_a[1], op->call_a[2], 0, 0, 0, 0);
    }
    c->state = 0;
    c->yield_val = 0;
    *(uint64_t *)((char *)c + 48) = op->call_a[0];
    *(uint64_t *)((char *)c + 56) = op->call_a[1];
    *(uint64_t *)((char *)c + 64) = op->call_a[2];
    __attribute__((musttail)) return ((nemo_rq_step_fn *)fn)(c, 0, 0, 0, 0, 0, 0, 0);
}

extern void raw_spin_rq_lock_nested(struct TaskFrame *frame);

// arm64's __preempt_count_add on the current task, as preempt_disable and
// preempt_enable do it where the count is kept (PREEMPT_COUNT); nothing where
// it is not. A run-queue op runs as one task from its lock to its unlock, and
// masked, so an enable here never has a preemption to make.
static inline void nemo_preempt_count_add(int32_t v) {
    if (!NEMO_PREEMPT_COUNT) return;
    char *t;
    __asm__ volatile("mrs %0, sp_el0" : "=r"(t));
    volatile int32_t *pc = (volatile int32_t *)(t + NEMO_TASK_TI_PREEMPT_OFFSET);
    *pc = *pc + v;
}

// raw_spin_rq_lock_nested in this configuration -- no SCHED_CORE or lockdep --
// is preempt_disable, then queued_spin_lock on rq->__lock: its fast path here,
// and false when the lock is contended, for Linux's to queue the waiter. Its
// unlock, and double_rq_lock's, is nemo_rq_unlock_fast's.
_Static_assert(NEMO_RAW_SPINLOCK_SIZE == 4, "rq->__lock is a bare qspinlock");
static inline bool nemo_rq_lock_word(char *rq) {
    uint32_t free = 0;
    return __atomic_compare_exchange_n((uint32_t *)(rq + NEMO_RQ_LOCK_OFFSET), &free, 1u,
                                       false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline bool nemo_rq_trylock(char *rq) {
    nemo_preempt_count_add(1);
    if (nemo_rq_lock_word(rq)) return true;
    nemo_preempt_count_add(-1);
    return false;
}

// raw_spin_rq_unlock: queued_spin_unlock's release of the locked byte, then
// preempt_enable.
static inline void nemo_rq_unlock_fast(char *rq) {
    __atomic_store_n((uint8_t *)(rq + NEMO_RQ_LOCK_OFFSET), 0, __ATOMIC_RELEASE);
    nemo_preempt_count_add(-1);
}
extern void double_rq_lock(struct TaskFrame *frame);
extern void update_rq_clock(struct TaskFrame *frame);
extern void activate_task(struct TaskFrame *frame);
extern void deactivate_task(struct TaskFrame *frame);
extern void dequeue_task(struct TaskFrame *frame);
extern void set_task_cpu(struct TaskFrame *frame);
extern void post_init_entity_util_avg(struct TaskFrame *frame);
extern void splice_balance_callbacks(struct TaskFrame *frame);
extern void balance_callbacks(struct TaskFrame *frame);

NEMO_RQ_STEP(nemo_rq_lock);

// Start a run-queue op of `kind` for `task`, under the caller when it is the
// current task's. A switch-in from the event loop and a wake-up's PSI op go at
// the top of the idle task's stack, which no chain uses (on the heap, every
// call they made took slab frames); an op runs to its end masked and never
// waits, so no two share it. Interrupts are masked before the op is placed:
// one in between woke a task whose op overwrote this one. A parentless op runs
// as a chain of its own through nemo_cps_call, which keeps the caller's.
static void nemo_rqop_start(uint32_t kind, void *task, struct TaskFrame *parent,
                            struct TaskFrame *resume, uint32_t want_block,
                            uint32_t mask) {
    uint64_t daif = nemo_irq_save();
    unsigned int core = get_core_id();
    void *current = nemo_core_of(core)->ctx.current;
    struct nemo_rqop *op;
    if (parent && parent->virtual_task_struct == current) {
        op = nemo_frame_below(parent, sizeof(struct nemo_rqop));
    } else if (!parent && ((kind == NEMO_RQ_SWITCH_IN && current == nemo_core_idle(core)) ||
                           kind == NEMO_RQ_PSI_WAKE)) {
        void *idle = nemo_core_idle(core);
        uintptr_t top = *(uintptr_t *)((char *)idle + NEMO_TASK_STACK_OFFSET) +
                        NEMO_TASK_PT_REGS_OFFSET;
        op = (struct nemo_rqop *)((top - sizeof(struct nemo_rqop)) &
                                  ~(uintptr_t)15);
        op->h.on_stack = 1;
    } else {
        op = slab_alloc_frame(sizeof(struct nemo_rqop));
    }
    if (!op) {
        _printk_sync("[NEMO-FATAL] run-queue op %u: no frame\n", kind);
        for (;;) __asm__ volatile("wfe");
    }
    __builtin_memset((char *)op + sizeof(struct TaskFrame), 0,
                     sizeof(*op) - sizeof(struct TaskFrame));
    op->h.handler = (void (*)(void *))nemo_rq_lock;
    op->h.parent_job = parent;
    op->h.state = 0;
    op->h.virtual_task_struct = nemo_core_of(core)->ctx.current;
    op->h.yield_val = 0;
    op->op = kind;
    op->core = core;
    op->task = task;
    op->resume = resume;
    op->want_block = want_block;
    op->mask = mask;
    op->daif = daif;
    if (kind == NEMO_RQ_SWITCH_IN) nemo_core_of(core)->perf.rq_switch++;
    if (kind == NEMO_RQ_WAKE) nemo_core_of(core)->perf.rq_wake++;
    if (!parent) {
        nemo_cps_call((void (*)(struct TaskFrame *))(void *)nemo_rq_lock, &op->h);
        return;
    }
    nemo_rq_lock(&op->h, 0, 0, 0, 0, 0, 0, 0);
}

// An op's end. Its fields are taken, and a heap op freed, while interrupts
// are masked and the core is busy: at the top of the idle task's stack, an
// interrupt's wake-up puts its own op where this one is, and one taken after
// the restore overwrote it before it was read -- that wake-up's continuation
// was queued twice, and this op's continuation lost.
static void nemo_rqop_finish(struct nemo_rqop *op) {
    struct TaskFrame *parent = op->h.parent_job;
    struct TaskFrame *resume = op->resume;
    void *task = op->task;
    uint32_t kind = op->op;
    int32_t result = op->result;
    unsigned int core = op->core;
    uint64_t daif = op->daif;
    if (!op->h.on_stack) slab_free_frame(op);
    nemo_core_of(core)->ctx.rqop_busy = 0;
    nemo_irq_restore(daif);
    switch (kind) {
    case NEMO_RQ_SWITCH_IN:
        nemo_dispatch_cps_frame_in_context(resume);
        return;
    case NEMO_RQ_SWITCH_OUT:
        nemo_core_of(core)->ctx.switch_next = resume;
        parent->yield_val = result;
        nemo_trampoline_direct(parent);
        return;
    case NEMO_RQ_WAKE:
        if (result) {
            struct TaskFrame *cont = nemo_unpark_continuation(task);
            if (cont) nemo_runnable(cont);
        }
        if (parent) {
            parent->yield_val = result;
            nemo_trampoline_direct(parent);
        }
        return;
    case NEMO_RQ_PSI_WAKE:
        nemo_runnable(resume);
        return;
    case NEMO_RQ_TICK:
        nemo_trampoline_direct(parent);
        return;
    case NEMO_RQ_NEW:
        nemo_el0_start_child(task);
        if (parent) nemo_trampoline_direct(parent);
        return;
    case NEMO_RQ_DEAD:
        nemo_finish_dead_task(task);
        return;
    }
}

NEMO_RQ_STEP(nemo_rq_finish) {
    nemo_rqop_finish((struct nemo_rqop *)frame);
}

NEMO_RQ_STEP(nemo_rq_validate);
NEMO_RQ_STEP(nemo_rq_unlock_rq);
NEMO_RQ_STEP(nemo_rq_retry);
NEMO_RQ_STEP(nemo_rq_in_clock);
NEMO_RQ_STEP(nemo_rq_out_clock);
NEMO_RQ_STEP(nemo_rq_wake_check);
NEMO_RQ_STEP(nemo_rq_new_clock);
NEMO_RQ_STEP(nemo_rq_psi_wake);
NEMO_RQ_STEP(nemo_rq_tick_clock);

// Mask, lock. The lock is retried until the task's run queue did not change
// under it, as __task_rq_lock does. A task moving here is still its old CPU's,
// and task_rq_lock (how __sched_setscheduler takes it) locks that run queue, so
// the move holds both, as move_queued_task does; otherwise a class change could
// slip between this core's set_next_task and the task's put_prev_task.
NEMO_RQ_STEP(nemo_rq_lock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    __asm__ volatile("msr daifset, #3" ::: "memory");
    nemo_core_of(op->core)->ctx.rqop_busy = 1;
    op->src_cpu = NEMO_TASK_U32(t, NEMO_TASK_TI_CPU_OFFSET);
    if (op->op == NEMO_RQ_SWITCH_IN) {
        op->rq = nemo_cpu_rq(op->core);
        op->src = NULL;
        if (op->src_cpu != op->core && op->src_cpu < NEMO_NR_CPUS) {
            op->src = nemo_cpu_rq(op->src_cpu);
            NEMO_RQ_CALL2(op, nemo_rq_validate, double_rq_lock, op->rq, op->src);
        }
    } else {
        op->rq = nemo_cpu_rq(op->src_cpu);
    }
    if (nemo_rq_trylock(op->rq)) NEMO_RQ_NEXT(nemo_rq_validate, 0);
    NEMO_RQ_CALL2(op, nemo_rq_validate, raw_spin_rq_lock_nested, op->rq, 0);
}

// Validate under the lock, then the operation's own steps.
NEMO_RQ_STEP(nemo_rq_validate) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    if (NEMO_TASK_U32(t, NEMO_TASK_TI_CPU_OFFSET) != op->src_cpu ||
        NEMO_TASK_I32(t, NEMO_TASK_ON_RQ_OFFSET) == NEMO_TASK_ON_RQ_MIGRATING ||
        (op->op == NEMO_RQ_SWITCH_IN &&
         (op->src != NULL) != (op->src_cpu != op->core && op->src_cpu < NEMO_NR_CPUS))) {
        if (op->src)
            NEMO_RQ_UNLOCK_NEXT(op->src, nemo_rq_unlock_rq);
        NEMO_RQ_UNLOCK_NEXT(op->rq, nemo_rq_retry);
    }
    switch (op->op) {
    case NEMO_RQ_SWITCH_IN: NEMO_RQ_NEXT(nemo_rq_in_clock, 0);
    case NEMO_RQ_SWITCH_OUT:
    case NEMO_RQ_DEAD:      NEMO_RQ_NEXT(nemo_rq_out_clock, 0);
    case NEMO_RQ_WAKE:      NEMO_RQ_NEXT(nemo_rq_wake_check, 0);
    case NEMO_RQ_PSI_WAKE:  NEMO_RQ_NEXT(nemo_rq_psi_wake, 0);
    case NEMO_RQ_TICK:      NEMO_RQ_NEXT(nemo_rq_tick_clock, 0);
    default:                NEMO_RQ_NEXT(nemo_rq_new_clock, 0);
    }
}

NEMO_RQ_STEP(nemo_rq_unlock_rq) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_UNLOCK_NEXT(op->rq, nemo_rq_retry);
}

// Moved under us: again.
NEMO_RQ_STEP(nemo_rq_retry) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    nemo_core_of(op->core)->perf.rq_retry++;
    nemo_irq_restore(op->daif);
    op->h.handler = (void (*)(void *))nemo_rq_lock;
    NEMO_RQ_NEXT(nemo_rq_lock, 0);
}

// The hooks of the switch nemoOS replaces -- perf's task contexts, rseq,
// membarrier's run-queue state, the mm's concurrency IDs, the block plug's
// time -- are Linux's inlines, run as Linux writes them by the switch-hooks
// shim (tools/linux-shim), which cps_lto_ld.sh links into vmlinux.o.
extern void nemo_switch_hooks(struct TaskFrame *frame);

//--- SWITCH_IN ----------------------------------------------------------------
NEMO_RQ_STEP(nemo_rq_in_src_clock);
NEMO_RQ_STEP(nemo_rq_in_deactivate);
NEMO_RQ_STEP(nemo_rq_in_put_src);
NEMO_RQ_STEP(nemo_rq_in_set_src_idle);
NEMO_RQ_STEP(nemo_rq_in_migrate);
NEMO_RQ_STEP(nemo_rq_in_set_cpu);
NEMO_RQ_STEP(nemo_rq_in_migrated);
NEMO_RQ_STEP(nemo_rq_in_unlock_src);
NEMO_RQ_STEP(nemo_rq_in_activate);
NEMO_RQ_STEP(nemo_rq_in_prev);
NEMO_RQ_STEP(nemo_rq_in_put_prev);
NEMO_RQ_STEP(nemo_rq_in_set_next);
NEMO_RQ_STEP(nemo_rq_in_switched);
NEMO_RQ_STEP(nemo_rq_in_psi);
NEMO_RQ_STEP(nemo_rq_in_switch_hooks);
NEMO_RQ_STEP(nemo_rq_in_splice);
NEMO_RQ_STEP(nemo_rq_in_unlock);
NEMO_RQ_STEP(nemo_rq_in_cb_src);
NEMO_RQ_STEP(nemo_rq_in_cb_rq);

NEMO_RQ_STEP(nemo_rq_in_clock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_CALL1(op, nemo_rq_in_src_clock, update_rq_clock, op->rq);
}

NEMO_RQ_STEP(nemo_rq_in_src_clock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (op->src)
        NEMO_RQ_CALL1(op, nemo_rq_in_deactivate, update_rq_clock, op->src);
    NEMO_RQ_NEXT(nemo_rq_in_deactivate, 0);
}

// Off src: dequeued only if Linux has it queued (never: the event loop's tasks are not queued there).
NEMO_RQ_STEP(nemo_rq_in_deactivate) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    if (op->src) {
        op->moved_curr = NEMO_RQ_FIELD(op->src, NEMO_RQ_CURR_OFFSET) == t;
        if (NEMO_TASK_I32(t, NEMO_TASK_ON_RQ_OFFSET) == NEMO_TASK_ON_RQ_QUEUED)
            NEMO_RQ_CALL(op, nemo_rq_in_put_src, deactivate_task, op->src, t,
                         NEMO_DEQUEUE_NOCLOCK);
        NEMO_RQ_NEXT(nemo_rq_in_put_src, 0);
    }
    NEMO_RQ_NEXT(nemo_rq_in_migrate, 0);
}

// It was src's curr.
NEMO_RQ_STEP(nemo_rq_in_put_src) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    if (op->moved_curr) {
        void *idle = NEMO_RQ_FIELD(op->src, NEMO_RQ_IDLE_OFFSET);
        NEMO_RQ_CALL(op, nemo_rq_in_set_src_idle,
                     nemo_task_class_op(t, NEMO_SCHED_CLASS_PUT_PREV_OFFSET),
                     op->src, t, idle);
    }
    NEMO_RQ_NEXT(nemo_rq_in_migrate, 0);
}

NEMO_RQ_STEP(nemo_rq_in_set_src_idle) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *idle = NEMO_RQ_FIELD(op->src, NEMO_RQ_IDLE_OFFSET);
    op->moved_curr = 2;
    NEMO_RQ_CALL(op, nemo_rq_in_migrate,
                 nemo_task_class_op(idle, NEMO_SCHED_CLASS_SET_NEXT_OFFSET),
                 op->src, idle, 1);
}

// A runnable task is queued in the event loop's sense, so its move is
// move_queued_task's: on_rq says migrating across set_task_cpu, which warns
// for a task neither running, waking nor queued (one preempted between setting
// a sleeping state and calling schedule()). Its PSI states leave the CPU it
// was on, as psi_dequeue of a migration does.
NEMO_RQ_STEP(nemo_rq_in_migrate) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    if (op->moved_curr == 2) {
        void *idle = NEMO_RQ_FIELD(op->src, NEMO_RQ_IDLE_OFFSET);
        NEMO_RQ_FIELD(op->src, NEMO_RQ_CURR_OFFSET) = idle;
        NEMO_RQ_FIELD(op->src, NEMO_RQ_DONOR_OFFSET) = idle;
        op->moved_curr = 0;
    }
    if (NEMO_TASK_U32(t, NEMO_TASK_TI_CPU_OFFSET) != op->core) {
        nemo_core_of(op->core)->perf.rq_migrate++;
        op->migrated = 1;
        if (NEMO_EVENT_SCHED)
            NEMO_TASK_I32(t, NEMO_TASK_ON_RQ_OFFSET) = NEMO_TASK_ON_RQ_MIGRATING;
        op->psi_moved = nemo_psi_on() ? nemo_psi_flags(t) : 0;
        if (op->psi_moved)
            NEMO_RQ_CALL(op, nemo_rq_in_set_cpu, psi_task_change, t, op->psi_moved, 0);
        NEMO_RQ_CALL2(op, nemo_rq_in_migrated, set_task_cpu, t, op->core);
    }
    NEMO_RQ_NEXT(nemo_rq_in_migrated, 0);
}

NEMO_RQ_STEP(nemo_rq_in_set_cpu) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_CALL2(op, nemo_rq_in_migrated, set_task_cpu, op->task, op->core);
}

// psi_enqueue with ENQUEUE_MIGRATED: the states it left with, here. The balance
// callbacks put_prev_task and set_next_task of an RT or deadline task queue run
// once the lock is dropped, as __sched_setscheduler does; left queued, the
// next rq_pin_lock warns.
NEMO_RQ_STEP(nemo_rq_in_migrated) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (NEMO_EVENT_SCHED && op->migrated)
        NEMO_TASK_I32(op->task, NEMO_TASK_ON_RQ_OFFSET) = 0;
    if (op->psi_moved) {
        uint32_t set = op->psi_moved;
        op->psi_moved = 0;
        NEMO_RQ_CALL(op, nemo_rq_in_migrated, psi_task_change, op->task, 0, set);
    }
    if (op->src && NEMO_RQ_FIELD(op->src, NEMO_RQ_BALANCE_CALLBACK_OFFSET))
        NEMO_RQ_CALL1(op, nemo_rq_in_unlock_src, splice_balance_callbacks,
                      op->src);
    NEMO_RQ_NEXT(nemo_rq_in_unlock_src, 0);
}

// r0: src's spliced balance callbacks, or none.
NEMO_RQ_STEP(nemo_rq_in_unlock_src) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (op->src) {
        op->cb_src = (void *)(uintptr_t)r0;
        NEMO_RQ_UNLOCK_NEXT(op->src, nemo_rq_in_activate);
    }
    NEMO_RQ_NEXT(nemo_rq_in_activate, 0);
}

NEMO_RQ_STEP(nemo_rq_in_activate) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    if (!NEMO_EVENT_SCHED &&
        NEMO_TASK_I32(t, NEMO_TASK_ON_RQ_OFFSET) != NEMO_TASK_ON_RQ_QUEUED)
        NEMO_RQ_CALL(op, nemo_rq_in_prev, activate_task, op->rq, t,
                     NEMO_ENQUEUE_NOCLOCK |
                         (op->migrated ? NEMO_ENQUEUE_MIGRATED : 0));
    NEMO_RQ_NEXT(nemo_rq_in_prev, 0);
}

// migrate_disable_switch: a task leaving its CPU inside migrate_disable()
// may run only on its CPU (rq->cpu, its task_cpu) until migrate_enable()
// gives its mask back, as __schedule pins it. __do_set_cpus_allowed with SCA_MIGRATE_DISABLE sets
// cpus_ptr alone for every class, and widens the mm's mask by nothing.
// Without it an idle core stole a task preempted in such a section, and
// set_task_cpu warned and faulted (LTP msgstress01).
extern const unsigned long cpu_bit_bitmap[];
static void nemo_migrate_disable_switch(void *t) {
    if (!*(volatile uint16_t *)((char *)t + NEMO_TASK_MIGRATION_DISABLED_OFFSET)) return;
    const void **ptr = (const void **)((char *)t + NEMO_TASK_CPUS_PTR_OFFSET);
    if (*ptr != (char *)t + NEMO_TASK_CPUS_MASK_OFFSET) return;
    uint32_t cpu = NEMO_TASK_U32(t, NEMO_TASK_TI_CPU_OFFSET);
    *ptr = (const char *)cpu_bit_bitmap + (1u + cpu) * NEMO_CPU_BIT_BITMAP_ROW_BYTES;
}

// __schedule's ++*switch_count for a task switched away from: nvcsw for one
// that called it in a sleeping state, nivcsw for one preempted or yielding
// (getrusage, /proc/<pid>/status).
static inline void nemo_count_switch(void *t, bool voluntary) {
    ++*(volatile unsigned long *)((char *)t + (voluntary ? NEMO_TASK_NVCSW_OFFSET
                                                         : NEMO_TASK_NIVCSW_OFFSET));
}

// A previous task that is not the idle task was running and did not leave
// through __schedule: account it before it is put.
NEMO_RQ_STEP(nemo_rq_in_prev) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    op->prev = NEMO_RQ_FIELD(op->rq, NEMO_RQ_CURR_OFFSET);
    if (op->prev == op->task) NEMO_RQ_NEXT(nemo_rq_in_splice, 0);
    if (NEMO_EVENT_SCHED &&
        op->prev != NEMO_RQ_FIELD(op->rq, NEMO_RQ_IDLE_OFFSET)) {
        if (nemo_acct_native(op->rq, op->prev)) {
            nemo_acct_update_curr(op->rq, op->prev);
            NEMO_RQ_NEXT(nemo_rq_in_put_prev, 0);
        }
        NEMO_RQ_CALL1(op, nemo_rq_in_put_prev,
                     nemo_task_class_op(op->prev, NEMO_SCHED_CLASS_UPDATE_CURR_OFFSET),
                     op->rq);
    }
    NEMO_RQ_NEXT(nemo_rq_in_put_prev, 0);
}

NEMO_RQ_STEP(nemo_rq_in_put_prev) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (op->prev != NEMO_RQ_FIELD(op->rq, NEMO_RQ_IDLE_OFFSET)) {
        nemo_group_leave(op->core, op->prev);
        if (nemo_acct_native(op->rq, op->prev)) {
            nemo_acct_put_prev(op->rq, op->prev);
            NEMO_RQ_NEXT(nemo_rq_in_set_next, 0);
        }
    }
    NEMO_RQ_CALL(op, nemo_rq_in_set_next,
                 nemo_task_class_op(op->prev, NEMO_SCHED_CLASS_PUT_PREV_OFFSET),
                 op->rq, op->prev, op->task);
}

NEMO_RQ_STEP(nemo_rq_in_set_next) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (nemo_acct_switch_to(op->rq, op->task)) NEMO_RQ_NEXT(nemo_rq_in_switched, 0);
    NEMO_RQ_CALL(op, nemo_rq_in_switched,
                 nemo_task_class_op(op->task, NEMO_SCHED_CLASS_SET_NEXT_OFFSET),
                 op->rq, op->task, 1);
}

// Counts the switch as __schedule does (/proc/stat ctxt, nr_context_switches);
// a previous task still here was preempted.
NEMO_RQ_STEP(nemo_rq_in_switched) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    if (NEMO_RQ_FIELD(op->rq, NEMO_RQ_CURR_OFFSET) != t) {
        ++*(volatile uint64_t *)(op->rq + NEMO_RQ_NR_SWITCHES_OFFSET);
        if (op->prev != NEMO_RQ_FIELD(op->rq, NEMO_RQ_IDLE_OFFSET))
            nemo_count_switch(op->prev, false);
    }
    NEMO_RQ_FIELD(op->rq, NEMO_RQ_CURR_OFFSET) = t;
    NEMO_RQ_FIELD(op->rq, NEMO_RQ_DONOR_OFFSET) = t;
    nemo_note_pick(op->core, t, NEMO_RQ_FIELD(op->rq, NEMO_RQ_IDLE_OFFSET));
    if (op->prev != NEMO_RQ_FIELD(op->rq, NEMO_RQ_IDLE_OFFSET)) {
        nemo_migrate_disable_switch(op->prev);
        __atomic_store_n((int32_t *)((char *)op->prev + NEMO_TASK_ON_CPU_OFFSET),
                         0, __ATOMIC_RELEASE);
    }
    NEMO_TASK_I32(t, NEMO_TASK_ON_CPU_OFFSET) = 1;
    if (NEMO_EVENT_SCHED)
        *(volatile uint32_t *)(op->rq + NEMO_RQ_NR_RUNNING_OFFSET) = 1;
    NEMO_RQ_NEXT(nemo_rq_in_psi, 0);
}

// psi_sched_switch: the previous curr was preempted or is the idle task,
// runnable either way. The task switched to is runnable: one that
// became so without psi_enqueue -- before the run queues were tracked, at
// boot, or woken inside another operation -- has it now.
NEMO_RQ_STEP(nemo_rq_in_psi) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    if (!nemo_psi_on() || op->prev == t) NEMO_RQ_NEXT(nemo_rq_in_switch_hooks, 0);
    uint32_t f = nemo_psi_flags(t);
    if (NEMO_TASK_I32(t, NEMO_TASK_PID_OFFSET) && !(f & NEMO_TSK_RUNNING))
        NEMO_RQ_CALL(op, nemo_rq_in_psi, psi_task_change, t, f & NEMO_TSK_IOWAIT,
                     NEMO_TSK_RUNNING |
                         ((f & NEMO_TSK_MEMSTALL) ? NEMO_TSK_MEMSTALL_RUNNING : 0));
    NEMO_RQ_CALL(op, nemo_rq_in_switch_hooks, psi_task_switch, op->prev, t, 0);
}

// prepare_task_switch's and finish_task_switch's hooks for the previous curr
// and the task switched to.
NEMO_RQ_STEP(nemo_rq_in_switch_hooks) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (op->prev == op->task) NEMO_RQ_NEXT(nemo_rq_in_splice, 0);
    NEMO_RQ_CALL(op, nemo_rq_in_splice, nemo_switch_hooks, op->rq, op->prev, op->task);
}

NEMO_RQ_STEP(nemo_rq_in_splice) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (NEMO_RQ_FIELD(op->rq, NEMO_RQ_BALANCE_CALLBACK_OFFSET))
        NEMO_RQ_CALL1(op, nemo_rq_in_unlock, splice_balance_callbacks, op->rq);
    NEMO_RQ_NEXT(nemo_rq_in_unlock, 0);
}

// r0: rq's spliced balance callbacks, or none.
NEMO_RQ_STEP(nemo_rq_in_unlock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    op->cb_rq = (void *)(uintptr_t)r0;
    NEMO_RQ_UNLOCK_NEXT(op->rq, nemo_rq_in_cb_src);
}

NEMO_RQ_STEP(nemo_rq_in_cb_src) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (op->cb_src)
        NEMO_RQ_CALL2(op, nemo_rq_in_cb_rq, balance_callbacks, op->src, op->cb_src);
    NEMO_RQ_NEXT(nemo_rq_in_cb_rq, 0);
}

NEMO_RQ_STEP(nemo_rq_in_cb_rq) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (op->cb_rq)
        NEMO_RQ_CALL2(op, nemo_rq_finish, balance_callbacks, op->rq, op->cb_rq);
    NEMO_RQ_NEXT(nemo_rq_finish, 0);
}

//--- SWITCH_OUT, DEAD ---------------------------------------------------------
NEMO_RQ_STEP(nemo_rq_out_block);
NEMO_RQ_STEP(nemo_rq_out_dequeued);
NEMO_RQ_STEP(nemo_rq_out_curr);
NEMO_RQ_STEP(nemo_rq_out_put_prev);
NEMO_RQ_STEP(nemo_rq_out_set_next);
NEMO_RQ_STEP(nemo_rq_out_switched);
NEMO_RQ_STEP(nemo_rq_out_psi);
NEMO_RQ_STEP(nemo_rq_out_switch_hooks);
NEMO_RQ_STEP(nemo_rq_out_splice);
NEMO_RQ_STEP(nemo_rq_out_unlock);
NEMO_RQ_STEP(nemo_rq_out_cb);

NEMO_RQ_STEP(nemo_rq_out_clock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_CALL1(op, nemo_rq_out_block, update_rq_clock, op->rq);
}

// A throttled task leaves the CPU as a blocking task does,
// runnable and TASK_RUNNING, still on_rq as throttle_cfs_rq_work leaves it. A
// sleeper with a signal pending goes back to TASK_RUNNING (try_to_block_task);
// otherwise block_task's dequeue_task with DEQUEUE_SLEEP and DEQUEUE_SPECIAL,
// since a delayed dequeue waits for a pick never made here. The task
// was never queued, and blocking is parking.
NEMO_RQ_STEP(nemo_rq_out_block) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    uint32_t st = NEMO_TASK_U32(t, NEMO_TASK_STATE_OFFSET);
    if (op->want_block == NEMO_RQ_THROTTLE) {
        op->result = NEMO_RQ_THROTTLE;
    } else if (op->want_block && st) {
        if (nemo_signal_pending_state(st, t)) {
            __atomic_store_n((uint32_t *)((char *)t + NEMO_TASK_STATE_OFFSET),
                             0u, __ATOMIC_RELAXED);
        } else {
            op->result = 1;
            if (!NEMO_EVENT_SCHED &&
                NEMO_TASK_I32(t, NEMO_TASK_ON_RQ_OFFSET) == NEMO_TASK_ON_RQ_QUEUED)
                NEMO_RQ_CALL(op, nemo_rq_out_dequeued, dequeue_task, op->rq, t,
                             NEMO_DEQUEUE_SLEEP | NEMO_DEQUEUE_SPECIAL |
                                 NEMO_DEQUEUE_NOCLOCK);
        }
    }
    NEMO_RQ_NEXT(nemo_rq_out_curr, 0);
}

// r0: whether dequeue_task dequeued it.
NEMO_RQ_STEP(nemo_rq_out_dequeued) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if ((uint8_t)r0)
        __atomic_store_n((int32_t *)((char *)op->task + NEMO_TASK_ON_RQ_OFFSET),
                         0, __ATOMIC_RELEASE);
    NEMO_RQ_NEXT(nemo_rq_out_curr, 0);
}

// The task's runtime since the last tick or dispatch, by Linux's own
// accounting: put_prev_entity accounts only a queued entity, and the running
// one is not.
NEMO_RQ_STEP(nemo_rq_out_curr) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    if (NEMO_RQ_FIELD(op->rq, NEMO_RQ_CURR_OFFSET) == t) {
        if (NEMO_EVENT_SCHED) {
            if (nemo_acct_native(op->rq, t)) {
                nemo_acct_update_curr(op->rq, t);
                NEMO_RQ_NEXT(nemo_rq_out_put_prev, 0);
            }
            NEMO_RQ_CALL1(op, nemo_rq_out_put_prev,
                         nemo_task_class_op(t, NEMO_SCHED_CLASS_UPDATE_CURR_OFFSET),
                         op->rq);
        }
        NEMO_RQ_NEXT(nemo_rq_out_put_prev, 0);
    }
    if (op->result) nemo_note_block(op->core, t);
    NEMO_RQ_NEXT(nemo_rq_out_splice, 0);
}

static inline void *nemo_rq_out_next(struct nemo_rqop *op) {
    return op->resume ? op->resume->virtual_task_struct
                      : NEMO_RQ_FIELD(op->rq, NEMO_RQ_IDLE_OFFSET);
}

// The task's lag is taken as dequeue_entity takes it: after update_curr and
// before the queue gives up its next task. A task blocking on a core whose
// event loop would run this queue's first task next switches to it as
// pick_next_task and context_switch do, under this lock with no idle between;
// so does a preempted or yielding fair task when what the queue gives up next
// comes before its key, rather than two locked switches through idle (LTP
// starvation). Otherwise the switch is to the idle task, as the core may wait.
NEMO_RQ_STEP(nemo_rq_out_put_prev) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    nemo_group_leave(op->core, t);
    if (op->result) nemo_note_block(op->core, t);
    if (NEMO_EVENT_SCHED && op->op == NEMO_RQ_SWITCH_OUT &&
        op->rq == nemo_cpu_rq(op->core)) {
        if (op->result) {
            op->resume = nemo_switch_take_next(op->core, t, NULL);
        } else if (NEMO_TASK_I32(t, NEMO_TASK_PRIO_OFFSET) >= NEMO_MAX_RT_PRIO &&
                   nemo_task_allowed_on(t, op->core)) {
            uint64_t self_key = nemo_task_vkey(t);
            op->resume = nemo_switch_take_next(op->core, t, &self_key);
        }
    }
    if (nemo_acct_native(op->rq, t)) {
        nemo_acct_put_prev(op->rq, t);
        NEMO_RQ_NEXT(nemo_rq_out_set_next, 0);
    }
    NEMO_RQ_CALL(op, nemo_rq_out_set_next,
                 nemo_task_class_op(t, NEMO_SCHED_CLASS_PUT_PREV_OFFSET),
                 op->rq, t, nemo_rq_out_next(op));
}

NEMO_RQ_STEP(nemo_rq_out_set_next) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *next = nemo_rq_out_next(op);
    if (nemo_acct_switch_to(op->rq, next)) NEMO_RQ_NEXT(nemo_rq_out_switched, 0);
    NEMO_RQ_CALL(op, nemo_rq_out_switched,
                 nemo_task_class_op(next, NEMO_SCHED_CLASS_SET_NEXT_OFFSET),
                 op->rq, next, 1);
}

NEMO_RQ_STEP(nemo_rq_out_switched) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *next = nemo_rq_out_next(op);
    if (NEMO_RQ_FIELD(op->rq, NEMO_RQ_CURR_OFFSET) != next) {
        ++*(volatile uint64_t *)(op->rq + NEMO_RQ_NR_SWITCHES_OFFSET);
        nemo_count_switch(op->task, op->want_block == 1u);
    }
    NEMO_RQ_FIELD(op->rq, NEMO_RQ_CURR_OFFSET) = next;
    NEMO_RQ_FIELD(op->rq, NEMO_RQ_DONOR_OFFSET) = next;
    nemo_note_pick(op->core, next, NEMO_RQ_FIELD(op->rq, NEMO_RQ_IDLE_OFFSET));
    nemo_migrate_disable_switch(op->task);
    __atomic_store_n((int32_t *)((char *)op->task + NEMO_TASK_ON_CPU_OFFSET), 0,
                     __ATOMIC_RELEASE);
    if (op->resume)
        NEMO_TASK_I32(next, NEMO_TASK_ON_CPU_OFFSET) = 1;
    if (NEMO_EVENT_SCHED)
        *(volatile uint32_t *)(op->rq + NEMO_RQ_NR_RUNNING_OFFSET) =
            op->resume ? 1u : 0u;
    NEMO_RQ_NEXT(nemo_rq_out_psi, 0);
}

// psi_sched_switch: a blocking or exiting task sleeps; one preempted,
// yielding or throttled stays runnable. The task switched to, taken
// from the queue, is runnable as at a switch-in (nemo_rq_in_psi).
NEMO_RQ_STEP(nemo_rq_out_psi) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *next = nemo_rq_out_next(op);
    if (!nemo_psi_on() || next == op->task) NEMO_RQ_NEXT(nemo_rq_out_switch_hooks, 0);
    uint32_t f = nemo_psi_flags(next);
    if (op->resume && NEMO_TASK_I32(next, NEMO_TASK_PID_OFFSET) &&
        !(f & NEMO_TSK_RUNNING))
        NEMO_RQ_CALL(op, nemo_rq_out_psi, psi_task_change, next, f & NEMO_TSK_IOWAIT,
                     NEMO_TSK_RUNNING |
                         ((f & NEMO_TSK_MEMSTALL) ? NEMO_TSK_MEMSTALL_RUNNING : 0));
    NEMO_RQ_CALL(op, nemo_rq_out_switch_hooks, psi_task_switch, op->task, next,
                 op->result == 1);
}

// prepare_task_switch's and finish_task_switch's hooks for the task leaving
// and the one switched to (the idle task when none is).
NEMO_RQ_STEP(nemo_rq_out_switch_hooks) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *next = nemo_rq_out_next(op);
    if (next == op->task) NEMO_RQ_NEXT(nemo_rq_out_splice, 0);
    NEMO_RQ_CALL(op, nemo_rq_out_splice, nemo_switch_hooks, op->rq, op->task, next);
}

NEMO_RQ_STEP(nemo_rq_out_splice) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (NEMO_RQ_FIELD(op->rq, NEMO_RQ_BALANCE_CALLBACK_OFFSET))
        NEMO_RQ_CALL1(op, nemo_rq_out_unlock, splice_balance_callbacks, op->rq);
    NEMO_RQ_NEXT(nemo_rq_out_unlock, 0);
}

// r0: rq's spliced balance callbacks, or none.
NEMO_RQ_STEP(nemo_rq_out_unlock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    op->cb_rq = (void *)(uintptr_t)r0;
    NEMO_RQ_UNLOCK_NEXT(op->rq, nemo_rq_out_cb);
}

NEMO_RQ_STEP(nemo_rq_out_cb) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (op->cb_rq)
        NEMO_RQ_CALL2(op, nemo_rq_finish, balance_callbacks, op->rq, op->cb_rq);
    NEMO_RQ_NEXT(nemo_rq_finish, 0);
}

//--- WAKE ---------------------------------------------------------------------
NEMO_RQ_STEP(nemo_rq_wake_activate);
NEMO_RQ_STEP(nemo_rq_wake_running);
NEMO_RQ_STEP(nemo_rq_wake_unlock);

// A still-queued task is only made running, as ttwu_runnable does.
NEMO_RQ_STEP(nemo_rq_wake_check) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    void *t = op->task;
    uint32_t st = NEMO_TASK_U32(t, NEMO_TASK_STATE_OFFSET);
    if (st == 0u || !(st & op->mask) || (st & NEMO_TASK_DEAD)) {
        op->result = 0;
        NEMO_RQ_NEXT(nemo_rq_wake_unlock, 0);
    }
    op->result = 1;
    if (NEMO_TASK_I32(t, NEMO_TASK_ON_RQ_OFFSET))
        NEMO_RQ_NEXT(nemo_rq_wake_running, 0);
    NEMO_RQ_CALL1(op, nemo_rq_wake_activate, update_rq_clock, op->rq);
}

NEMO_RQ_STEP(nemo_rq_wake_activate) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_CALL(op, nemo_rq_wake_running, activate_task, op->rq, op->task,
                 NEMO_ENQUEUE_WAKEUP | NEMO_ENQUEUE_NOCLOCK);
}

/* ttwu_do_wakeup */
NEMO_RQ_STEP(nemo_rq_wake_running) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    __atomic_store_n((uint32_t *)((char *)op->task + NEMO_TASK_STATE_OFFSET),
                     0u, __ATOMIC_RELEASE);
    NEMO_RQ_NEXT(nemo_rq_wake_unlock, 0);
}

NEMO_RQ_STEP(nemo_rq_wake_unlock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_UNLOCK_NEXT(op->rq, nemo_rq_finish);
}

//--- PSI_WAKE -----------------------------------------------------------------
// psi_enqueue of a wake-up, under the lock of the task's CPU: it is
// runnable again, its iowait is over, and a memory stall runs again. Those
// last two are read from its PSI states, which psi_task_switch set from
// in_iowait and in_memstall as it went to sleep. The task's continuation,
// unparked, is queued at the end (nemo_rqop_finish).
// TICK: an interrupt's accounting of the running fair task the switch's native
// accounting does not cover, by its class's update_curr under the run queue's
// lock, as the switch does at a task's leaving. Not when the task has left the
// CPU since the interrupt, which its leaving accounted.
NEMO_RQ_STEP(nemo_rq_tick_update);
NEMO_RQ_STEP(nemo_rq_tick_unlock);
NEMO_RQ_STEP(nemo_rq_tick_clock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (NEMO_RQ_FIELD(op->rq, NEMO_RQ_CURR_OFFSET) != op->task)
        NEMO_RQ_NEXT(nemo_rq_tick_unlock, 0);
    NEMO_RQ_CALL1(op, nemo_rq_tick_update, update_rq_clock, op->rq);
}

NEMO_RQ_STEP(nemo_rq_tick_update) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_CALL1(op, nemo_rq_tick_unlock,
                  nemo_task_class_op(op->task, NEMO_SCHED_CLASS_UPDATE_CURR_OFFSET),
                  op->rq);
}

NEMO_RQ_STEP(nemo_rq_tick_unlock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_UNLOCK_NEXT(op->rq, nemo_rq_finish);
}

NEMO_RQ_STEP(nemo_rq_psi_wake) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    uint32_t f = nemo_psi_flags(op->task);
    if (f & NEMO_TSK_RUNNING) NEMO_RQ_NEXT(nemo_rq_wake_unlock, 0);
    NEMO_RQ_CALL(op, nemo_rq_wake_unlock, psi_task_change, op->task,
                 f & NEMO_TSK_IOWAIT,
                 NEMO_TSK_RUNNING | ((f & NEMO_TSK_MEMSTALL) ? NEMO_TSK_MEMSTALL_RUNNING : 0));
}

// A parked task's continuation, queued: through psi_enqueue first when PSI
// is on. Not from inside another operation on this core, which holds a
// run-queue lock and would be reentered (counted; Linux wakes nothing under
// the lock either).
static unsigned long nemo_psi_wake_nested;
static void nemo_wake_runnable(void *task, struct TaskFrame *cont) {
    unsigned int core = get_core_id();
    if (nemo_psi_on() && task && !nemo_core_of(core)->ctx.rqop_busy) {
        nemo_rqop_start(NEMO_RQ_PSI_WAKE, task, NULL, cont, 0, 0);
        return;
    }
    if (nemo_psi_on() && task) nemo_psi_wake_nested++;
    nemo_runnable(cont);
}

//--- NEW ----------------------------------------------------------------------
NEMO_RQ_STEP(nemo_rq_new_init);
NEMO_RQ_STEP(nemo_rq_new_activate);
NEMO_RQ_STEP(nemo_rq_new_unlock);

NEMO_RQ_STEP(nemo_rq_new_clock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_CALL1(op, nemo_rq_new_init, update_rq_clock, op->rq);
}

// A new task's deadline, as place_entity sets it for ENQUEUE_INITIAL: half a
// slice past its vruntime. sched_fork resets the vruntime and leaves the
// parent's deadline, hundreds of milliseconds ahead of a vruntime that starts at
// 0, and the event loop's path never reaches place_entity to replace it.
NEMO_RQ_STEP(nemo_rq_new_init) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (NEMO_EVENT_SCHED) {
        char *se = NEMO_SE(op->task);
        uint64_t weight = NEMO_U64(se, NEMO_SE_LOAD_WEIGHT_OFFSET);
        if (weight)
            NEMO_U64(se, NEMO_SE_DEADLINE_OFFSET) =
                NEMO_U64(se, NEMO_SE_VRUNTIME_OFFSET) +
                nemo_vdelta(NEMO_U64(se, NEMO_SE_SLICE_OFFSET), weight) / 2;
    }
    NEMO_RQ_CALL1(op, nemo_rq_new_activate, post_init_entity_util_avg, op->task);
}

// psi_enqueue of a new task: runnable.
NEMO_RQ_STEP(nemo_rq_new_activate) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    if (!NEMO_EVENT_SCHED)
        NEMO_RQ_CALL(op, nemo_rq_new_unlock, activate_task, op->rq, op->task,
                     NEMO_ENQUEUE_NOCLOCK | NEMO_ENQUEUE_INITIAL);
    if (nemo_psi_on())
        NEMO_RQ_CALL(op, nemo_rq_new_unlock, psi_task_change, op->task, 0,
                     NEMO_TSK_RUNNING);
    NEMO_RQ_NEXT(nemo_rq_new_unlock, 0);
}

NEMO_RQ_STEP(nemo_rq_new_unlock) {
    struct nemo_rqop *op = (struct nemo_rqop *)frame;
    NEMO_RQ_UNLOCK_NEXT(op->rq, nemo_rq_finish);
}

// Every CPS call and return passes through here, twice per call, so the common
// cases are decided first and without a stack frame; the slow path is separate
// because sharing one saved seven callee-saved registers on every pass. A
// run-queue op is entered directly: installing its task's address space could
// yield under the run-queue lock. The same task on the same core has nothing
// to install, since its own Linux code keeps TTBR0 itself (activate_mm,
// kthread_use_mm); a trap from EL0 clears installed, so it comes the long way.
void nemo_trampoline(struct TaskFrame *frame) {
    unsigned int core = nemo_user_core_index();
    if (frame && nemo_is_rqop_frame(frame)) {
        __attribute__((musttail)) return nemo_trampoline_direct(frame);
    }
    void *want = frame->virtual_task_struct;
    if (want && want == nemo_core_of(core)->ctx.installed &&
        want == nemo_core_of(core)->ctx.current) {
        __attribute__((musttail)) return nemo_trampoline_direct(frame);
    }
    __attribute__((musttail)) return nemo_dispatch_cps_frame_in_context(frame);
}

// The first frame of a trap from EL0, on this core: the task was running in
// user space here, so its address space and its user TLS register are this
// core's already, and only sp_el0 -- which held the user stack pointer --
// has to be the task again. Entered directly then; otherwise, if the core's
// record of its address space says another one, the long way.
void nemo_el0_enter(struct TaskFrame *frame) {
    unsigned int core = nemo_user_core_index();
    void *task = frame->virtual_task_struct;
    void *mm = *(void *const *)((char *)task + NEMO_TASK_MM_OFFSET);
    if (!mm || !nemo_mm_installed_here(core, mm)) {
        __attribute__((musttail)) return nemo_trampoline(frame);
    }
    nemo_set_current(core, task);
    nemo_core_of(core)->ctx.installed = task;
    __attribute__((musttail)) return nemo_trampoline_direct(frame);
}

// A direct call whose callee's frame does not go on the stack: the caller's
// frame is not on one, or the stack is full. The caller has
// stored its next state, the callee in its own yield_val and, in retry_state
// (+32), the state to retry from; the arguments are in x1..x7. The frame comes
// from nemo_cps_heap_frame with the caller as parent, and state -1 enters the
// callee with registers. A tail call, so the caller needs no native frame;
// with no frame to be had, the task is ended (nemo_cps_starved_frame), or the
// caller is retried on this core when it cannot be.
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl nemo_cps_heap_call\n"
    ".hidden nemo_cps_heap_call\n"
    ".type nemo_cps_heap_call, %function\n"
    "nemo_cps_heap_call:\n"
    "    stp  x29, x30, [sp, #-80]!\n"
    "    mov  x29, sp\n"
    "    stp  x0, x1, [sp, #16]\n"
    "    stp  x2, x3, [sp, #32]\n"
    "    stp  x4, x5, [sp, #48]\n"
    "    stp  x6, x7, [sp, #64]\n"
    "    ldr  x0, [x0, #40]\n"
    "    mov  x1, #256\n"
    "    bl   nemo_cps_frame_bytes\n"
    "    ldr  x1, [sp, #16]\n"
    "    ldr  x2, [x1, #40]\n"
    "    bl   nemo_cps_heap_frame\n"
    "    ldr  x9, [sp, #16]\n"
    "    cbz  x0, 9f\n"
    "    ldr  x10, [x0]\n"
    "    mov  w11, #-1\n"
    "    str  w11, [x0, #16]\n"

    "    ldr  x1, [sp, #24]\n"
    "    ldp  x2, x3, [sp, #32]\n"
    "    ldp  x4, x5, [sp, #48]\n"
    "    ldp  x6, x7, [sp, #64]\n"
    "    ldp  x29, x30, [sp], #80\n"
    "    br   x10\n"
    "9:  mov  x0, x9\n"
    "    bl   nemo_cps_starved_frame\n"
    "    cbnz x0, 8f\n"
    "    ldr  x9, [sp, #16]\n"
    "    ldr  w10, [x9, #32]\n"
    "    str  w10, [x9, #16]\n"
    "    mov  x0, x9\n"
    "    ldp  x29, x30, [sp], #80\n"
    "    b    enqueue_task_here\n"
    "8:  ldp  x29, x30, [sp], #80\n"
    "    b    nemo_trampoline\n"
    ".size nemo_cps_heap_call, .-nemo_cps_heap_call\n");

// Any other call's heap frame: an indirect call, a call of a Support function by name, a call entered
// from memory. The caller has stored the state to re-enter, the frame's size in
// its yield_val and the retry state at +32; the callee is in x7, arguments in
// x1..x6. The new frame gets the callee, its parent (the caller or a bridge)
// and the arguments from +48, and the caller is re-entered with it in r0 to
// write the rest of the header. With no frame to be had, as above.
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl nemo_cps_alloc_resume\n"
    ".hidden nemo_cps_alloc_resume\n"
    ".type nemo_cps_alloc_resume, %function\n"
    "nemo_cps_alloc_resume:\n"
    "    stp  x29, x30, [sp, #-80]!\n"
    "    mov  x29, sp\n"
    "    stp  x0, x1, [sp, #16]\n"
    "    stp  x2, x3, [sp, #32]\n"
    "    stp  x4, x5, [sp, #48]\n"
    "    stp  x6, x7, [sp, #64]\n"
    "    ldr  x0, [x0, #40]\n"
    "    ldr  x1, [sp, #16]\n"
    "    ldr  x2, [sp, #72]\n"
    "    bl   nemo_cps_heap_frame\n"
    "    ldr  x9, [sp, #16]\n"
    "    cbz  x0, 9f\n"
    "    ldp  x10, x11, [sp, #24]\n"
    "    stp  x10, x11, [x0, #48]\n"
    "    ldp  x10, x11, [sp, #40]\n"
    "    stp  x10, x11, [x0, #64]\n"
    "    ldp  x10, x11, [sp, #56]\n"
    "    stp  x10, x11, [x0, #80]\n"
    "    mov  x1, x0\n"
    "    mov  x0, x9\n"
    "    ldr  x10, [x9]\n"
    "    ldp  x29, x30, [sp], #80\n"
    "    br   x10\n"
    "9:  mov  x0, x9\n"
    "    bl   nemo_cps_starved_frame\n"
    "    cbnz x0, 8f\n"
    "    ldr  x9, [sp, #16]\n"
    "    ldr  w10, [x9, #32]\n"
    "    str  w10, [x9, #16]\n"
    "    mov  x0, x9\n"
    "    ldp  x29, x30, [sp], #80\n"
    "    b    enqueue_task_here\n"
    "8:  ldp  x29, x30, [sp], #80\n"
    "    b    nemo_trampoline\n"
    ".size nemo_cps_alloc_resume, .-nemo_cps_alloc_resume\n");

// A transformed function's return from a frame that is not simply popped:
// a heap frame, a parent of another task, or no parent.
// The result is already in the parent's yield_val.
void nemo_cps_release_return(struct TaskFrame *frame) {
    struct TaskFrame *parent = frame->parent_job;
    slab_free_frame(frame);
    if (parent) __attribute__((musttail)) return nemo_trampoline(parent);
}

// Make this core look like it is running the frame's task, as __switch_to
// would: current, the user TLS register copy_thread reads back, and the address
// space (FP/SIMD state is saved where a task leaves a core, nemo_leave_cpu).
// The mm switch goes under the frame with a record whose header comes first,
// since the switch's frame reads its task. check_and_switch_context can yield
// and finish on another core, so the record is written by whoever installed
// TTBR0, and mm_switch_pending keeps a second dispatch here from switching.
__attribute__((noinline))
static void nemo_dispatch_cps_frame_in_context(struct TaskFrame *frame) {
    extern void check_and_switch_context(struct TaskFrame *frame);
    extern char init_task;
    unsigned int core = nemo_user_core_index();
    void *want = frame->virtual_task_struct;
    nemo_set_current(core, want ? want : &init_task);
    if (want && nemo_core_of(core)->ctx.installed != want) {
        nemo_core_of(core)->ctx.installed = want;
        uint64_t tls = *(const uint64_t *)((char *)want + NEMO_TASK_USER_TLS_OFFSET);
        __asm__ volatile("msr tpidr_el0, %0" :: "r"(tls) : "memory");
    }
    void *mm = want ? *(void *const *)((char *)want + NEMO_TASK_MM_OFFSET) : NULL;

    if (!mm || nemo_mm_installed_here(core, mm)) {
        nemo_trampoline_direct(frame);
        return;
    }
    struct TaskFrame *record = nemo_frame_below(frame, 256);
    if (!record) {
        _printk_sync("[NEMO-FATAL] Unable to record MM switch for task %p\n",
                     frame->virtual_task_struct);
        slab_free_frame(frame);
        return;
    }
    record->handler = (void (*)(void *))nemo_record_mm_installed;
    record->parent_job = frame;
    record->state = 0;
    record->virtual_task_struct = want;
    record->yield_val = 0;
    struct TaskFrame *switch_frame = nemo_call_frame_below(
        record, (const void *)check_and_switch_context,
        nemo_cps_frame_bytes((const void *)check_and_switch_context, 1024),
        record);
    if (!switch_frame) {
        _printk_sync("[NEMO-FATAL] Unable to switch MM for CPS dispatch task %p\n",
                     frame->virtual_task_struct);
        slab_free_frame(record);
        slab_free_frame(frame);
        return;
    }
    nemo_core_of(core)->ctx.mm_switch_pending = mm;
    *(void **)((char *)record + 48) = mm;
    *(uint32_t *)((char *)record + 56) = core;

    *(void **)((char *)switch_frame + 48) = mm;
    nemo_trampoline_direct(switch_frame);
}

unsigned long nemo_fault_drain_entered;
unsigned long nemo_fault_drain_completed;
unsigned long nemo_fault_drain_exhausted;
unsigned long nemo_fault_drain_refused_nest;
unsigned long nemo_fault_drain_events;

__attribute__((unused))

static void nemo_complete_kernel_page_fault(struct TaskFrame *frame) {
    volatile uint32_t *completed =
        *(volatile uint32_t **)((char *)frame + 48);
    if (completed) {
        __atomic_store_n(completed, 1, __ATOMIC_RELEASE);
    }
    slab_free_frame(frame);
}

// Resolve a kernel page fault by running do_mem_abort to completion here. The
// inline drain runs other work on this stack that can fault too, so completion
// is one flag per nesting level, not per core. A fault
// that yields before completing is fatal: one that may sleep is resolved as a
// call, and retrying the instruction left the parked do_mem_abort
// reading these registers after this stack had moved on.
static int nemo_dispatch_linux_page_fault(uintptr_t address, uint64_t esr,
                                          void *regs, void *virtual_task,
                                          const char *origin) {
    extern void do_mem_abort(struct TaskFrame *frame);
    if (!regs || !virtual_task) {
        _printk_sync("[NEMO-FATAL] %s page fault without task context\n",
                     origin);
        return 0;
    }

    struct TaskFrame *completion = slab_alloc_frame(256);
    struct TaskFrame *frame = completion ? nemo_call_frame(
        (const void *)do_mem_abort,
        nemo_cps_frame_bytes((const void *)do_mem_abort, 256), completion,
        virtual_task) : NULL;
    if (!completion || !frame) {
        _printk_sync("[NEMO-FATAL] Unable to allocate %s page-fault frame\n",
                     origin);
        if (completion) slab_free_frame(completion);
        if (frame) slab_free_frame(frame);
        return 0;
    }

    unsigned int core = get_core_id();
    unsigned int depth = nemo_this_core()->fault_depth;
    if (depth > NEMO_FAULT_DRAIN_MAX_NEST) {
        _printk_sync("[NEMO-FATAL] %s page fault nested past the limit\n",
                     origin);
        slab_free_frame(completion);
        slab_free_frame(frame);
        return 0;
    }
    nemo_this_core()->fault_depth = depth + 1u;
    nemo_this_core()->fault_completed[depth] = 0;
    completion->handler =
        (void (*)(void *))nemo_complete_kernel_page_fault;
    completion->parent_job = NULL;
    completion->state = 0;
    completion->virtual_task_struct = virtual_task;
    completion->on_stack = 0;
    *(volatile uint32_t **)((char *)completion + 48) = &nemo_this_core()->fault_completed[depth];

    *(uintptr_t *)((char *)frame + 48) = address;
    *(uint64_t *)((char *)frame + 56) = esr;
    *(void **)((char *)frame + 64) = regs;

    nemo_cps_call(nemo_trampoline, frame);
    nemo_this_core()->fault_depth = depth;
    if (!nemo_this_core()->fault_completed[depth]) {
        const uint64_t *r = (const uint64_t *)regs;
        _printk_sync("[NEMO-FATAL] %s page fault yielded before completion "
                     "address=%p pc=%p esr=%p sp=%p\n",
                     origin, (void *)address,
                     r ? (void *)(uintptr_t)r[32] : (void *)0,
                     (void *)(uintptr_t)esr,
                     r ? (void *)(uintptr_t)r[31] : (void *)0);
        return 0;
    }
    return 1;
}

static int nemo_fixup_uaccess_fault(uintptr_t far, uint64_t esr, void *regs);
static int nemo_fixup_inline_uaccess_fault(uintptr_t far, uint64_t esr, void *regs);
// The task that faulted is the one this core is running, made current (sp_el0)
// by the dispatcher; handled as another core's task, a fault searched the wrong
// mm and failed the uaccess with EFAULT.
int nemo_handle_kernel_page_fault(uintptr_t address, uint64_t esr, void *regs) {
    if (nemo_fixup_uaccess_fault(address, esr, regs)) return 1;
    if (nemo_fixup_inline_uaccess_fault(address, esr, regs)) return 1;
    void *virtual_task = nemo_this_core()->ctx.current;
    return nemo_dispatch_linux_page_fault(
        address, esr, regs, virtual_task, "EL1 user-access");
}

//===----------------------------------------------------------------------===//
// NemoOS x Linux printk Interception & PL011 UART Register-Direct Bridge
//===----------------------------------------------------------------------===//
#include <stdarg.h>

extern int vsnprintf(char *buf, unsigned long size, const char *fmt, va_list args);

// TTBR0 is the user's: the PL011 through its TTBR1 alias.
uintptr_t nemo_uart_base_address(void) {
    return NEMO_HIGH_UART_ALIAS;
}

void nemo_dump_user_translation(uintptr_t address) {
    uint64_t ttbr0;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));

    const uint64_t table_mask = 0x0000fffffffff000ULL;
    uint64_t *l1 = (uint64_t *)(uintptr_t)(ttbr0 & table_mask);
    uint64_t l1e = l1[(address >> 30) & 0x1ff];
    _printk_sync("[NEMO-MMU] TTBR0=%p VA=%p L1[%lu]=%p\n",
                 (void *)(uintptr_t)ttbr0, (void *)address,
                 (unsigned long)((address >> 30) & 0x1ff),
                 (void *)(uintptr_t)l1e);
    if ((l1e & 3) != 3) return;

    uint64_t *l2 = (uint64_t *)(uintptr_t)(l1e & table_mask);
    uint64_t l2e = l2[(address >> 21) & 0x1ff];
    _printk_sync("[NEMO-MMU] L2[%lu]=%p\n",
                 (unsigned long)((address >> 21) & 0x1ff),
                 (void *)(uintptr_t)l2e);
    if ((l2e & 3) != 3) return;

    uint64_t *l3 = (uint64_t *)(uintptr_t)(l2e & table_mask);
    uint64_t l3e = l3[(address >> 12) & 0x1ff];
    _printk_sync("[NEMO-MMU] L3[%lu]=%p\n",
                 (unsigned long)((address >> 12) & 0x1ff),
                 (void *)(uintptr_t)l3e);
}

// How much guest time the port spends pushing its own diagnostics out of the
// UART. With ttyAMA0 registered, Linux's PL011 driver configures and drives
// the same device, so the TX-full spin here is no longer the port's alone.
// The full suite did 1/50th of the baseline's work against an identical
// 1,340,000 timer interrupts, and nothing in the dispatch counters accounts
// for it, so the first thing to rule in or out is this loop.
unsigned long nemo_uart_tx_cycles;
unsigned long nemo_uart_tx_chars;

// PL011: wait while FR (0x18) has TXFF (bit 5) set, then write DR (0x0).
static __attribute__((always_inline)) inline void uart_putchar(char c) {
    uintptr_t uart_base = nemo_uart_base_address();
    uint64_t t0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t0));
    while (*(volatile uint32_t *)(uart_base + 0x18) & (1 << 5)) {
        nop();
    }
    *(volatile uint32_t *)(uart_base + 0x0) = c;
    uint64_t t1;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t1));
    nemo_uart_tx_cycles += t1 - t0;
    nemo_uart_tx_chars++;
}

long nemo_write_user_buffer(const void *user_buffer, unsigned long count) {
    char buffer[128];
    unsigned long written = 0;

    while (written < count) {
        unsigned long chunk = count - written;
        if (chunk > sizeof(buffer)) chunk = sizeof(buffer);
        unsigned long remaining = __arch_copy_from_user(
            buffer, (const char *)user_buffer + written, chunk);
        unsigned long copied = chunk - remaining;

        for (unsigned long i = 0; i < copied; ++i) {
            if (buffer[i] == '\n') uart_putchar('\r');
            uart_putchar(buffer[i]);
        }
        written += copied;
        if (remaining) return written ? (long)written : -14;
    }

    return (long)written;
}

long nemo_read_user_buffer(void *user_buffer, unsigned long count) {
    uintptr_t uart_base = nemo_uart_base_address();
    unsigned long read = 0;

    while (read < count) {
        while (*(volatile uint32_t *)(uart_base + 0x18) & (1 << 4)) {
            nop();
        }

        char c = (char)(*(volatile uint32_t *)(uart_base + 0x0) & 0xff);
        if (c == '\r') c = '\n';
        if (__arch_copy_to_user((char *)user_buffer + read, &c, 1)) {
            return read ? (long)read : -14;
        }

        ++read;
        if (c == '\n') break;
    }

    return (long)read;
}

static __attribute__((always_inline)) inline void uart_write_string(const char *str) {
    for (int i = 0; str[i] != '\0'; ++i) {
        if (str[i] == '\n') {
            uart_putchar('\r');
        }
        uart_putchar(str[i]);
    }
}

static __attribute__((always_inline)) inline void uart_write_unsigned(uint64_t value, uint32_t base) {
    uint64_t divisor = 1;
    while (value / divisor >= base) {
        divisor *= base;
    }

    do {
        uint32_t digit = (uint32_t)((value / divisor) % base);
        uart_putchar((char)(digit < 10 ? ('0' + digit) : ('a' + digit - 10)));
        divisor /= base;
    } while (divisor != 0);
}

// Strips the Linux KERN_SOH loglevel prefix ("\001" followed by a level
// digit, e.g. KERN_INFO) that pr_info()/pr_notice()/etc. bake directly into
// the literal format string. The real kernel's vprintk_emit() strips this
// two-byte prefix before formatting; our minimal parser must do the same or
// the raw control byte and level digit leak into the UART output verbatim.
static const char *printk_skip_level(const char *fmt) {
    if (fmt[0] == '\001' && fmt[1] != '\0') {
        return fmt + 2;
    }
    return fmt;
}

// Which core is writing a message to the UART, as its number plus one; 0 when
// none is. Each message goes out whole, or two cores' diagnostics interleave
// character by character.
static volatile uint32_t nemo_uart_owner;

// Takes the UART for one message with interrupts masked, so an interrupt on
// this core cannot start a second message under the first. Returns false when
// there is nothing to release: the MMU is off (atomics need Normal memory, and
// boot is on one core), this core already owns it (a fault inside a message
// prints another), or 50 ms went by (a garbled line is better than a hung core).
static bool nemo_uart_claim(uint64_t *daif) {
    *daif = nemo_irq_save();
    uint64_t sctlr, freq, t0;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    if (!(sctlr & 1u)) return false;
    uint32_t me = get_core_id() + 1u;
    if (__atomic_load_n(&nemo_uart_owner, __ATOMIC_RELAXED) == me) return false;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t0));
    for (;;) {
        uint32_t none = 0;
        if (__atomic_compare_exchange_n(&nemo_uart_owner, &none, me, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return true;
        uint64_t now;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
        if (now - t0 > freq / 20) return false;
        __asm__ volatile("yield");
    }
}

static void nemo_uart_release(bool claimed, uint64_t daif) {
    if (claimed) __atomic_store_n(&nemo_uart_owner, 0u, __ATOMIC_RELEASE);
    nemo_irq_restore(daif);
}

// Flags, width and precision are skipped although they consume no vararg, or
// the conversion is misdetected and every later argument is read from the
// wrong offset. h/hh are promoted to int; l/ll/z/j/t take a full long slot.
void _printk_sync(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    uint64_t daif;
    bool claimed = nemo_uart_claim(&daif);
    fmt = printk_skip_level(fmt);

    for (int i = 0; fmt[i] != '\0'; i++) {
        if (fmt[i] == '%' && fmt[i+1] != '\0') {
            i++;
            while (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' ||
                   fmt[i] == '#' || fmt[i] == '0') {
                i++;
            }
            if (fmt[i] == '*') {
                (void)va_arg(args, int);
                i++;
            } else {
                while (fmt[i] >= '0' && fmt[i] <= '9') i++;
            }
            if (fmt[i] == '.') {
                i++;
                if (fmt[i] == '*') {
                    (void)va_arg(args, int);
                    i++;
                } else {
                    while (fmt[i] >= '0' && fmt[i] <= '9') i++;
                }
            }
            bool wide = false;
            if (fmt[i] == 'h') {
                i++;
                if (fmt[i] == 'h') i++;
            } else if (fmt[i] == 'l') {
                wide = true;
                i++;
                if (fmt[i] == 'l') i++;
            } else if (fmt[i] == 'z' || fmt[i] == 'j' || fmt[i] == 't') {
                wide = true;
                i++;
            }

            if (fmt[i] == 's') {
                const char *s = va_arg(args, const char *);
                if (s) {
                    uart_write_string(s);
                } else {
                    uart_write_string("(null)");
                }
            } else if (fmt[i] == 'd' || fmt[i] == 'u') {
                long val = wide ? va_arg(args, long) : va_arg(args, int);
                if (fmt[i] == 'd' && val < 0) {
                    uart_putchar('-');
                    val = -val;
                }
                char dec_buf[32];
                int dec_idx = 0;
                if (val == 0) {
                    dec_buf[dec_idx++] = '0';
                } else {
                    while (val > 0) {
                        dec_buf[dec_idx++] = '0' + (val % 10);
                        val /= 10;
                    }
                }
                for (int j = dec_idx - 1; j >= 0; j--) {
                    uart_putchar(dec_buf[j]);
                }
            } else if (fmt[i] == 'x' || fmt[i] == 'X' || fmt[i] == 'p') {
                unsigned long val = (fmt[i] == 'p' || wide)
                    ? va_arg(args, unsigned long)
                    : va_arg(args, unsigned int);
                if (fmt[i] == 'p') {
                    uart_putchar('0');
                    uart_putchar('x');
                }
                char hex_buf[32];
                int hex_idx = 0;
                if (val == 0) {
                    hex_buf[hex_idx++] = '0';
                } else {
                    while (val > 0) {
                        unsigned long digit = val % 16;
                        if (digit < 10) {
                            hex_buf[hex_idx++] = '0' + digit;
                        } else {
                            hex_buf[hex_idx++] = 'a' + (digit - 10);
                        }
                        val /= 16;
                    }
                }
                for (int j = hex_idx - 1; j >= 0; j--) {
                    uart_putchar(hex_buf[j]);
                }
            } else if (fmt[i] == 'c') {
                char c = (char)va_arg(args, int);
                uart_putchar(c);
            } else if (fmt[i] == '%') {
                uart_putchar('%');
            }
        } else {
            if (fmt[i] == '\n') {
                uart_putchar('\r');
            }
            uart_putchar(fmt[i]);
        }
    }

    nemo_uart_release(claimed, daif);
    va_end(args);
}

// nemoOS's own diagnostics: Linux's printk is Linux's and is not shadowed.
#define _printk _printk_sync
#define __warn_printk _printk_sync

typedef void (*event_handler_t)(void *);
extern void enqueue_event_bridge(event_handler_t handler, void *context);

// Global Linux FDT pointer symbol
__attribute__((section(".data"), aligned(64))) uint64_t qemu_dtb_ptr = 0xDEADC0DEUL;
extern uint64_t __fdt_pointer;
// Linux functions are CPS-transformed before Support is linked.  Their public
// symbol therefore receives a TaskFrame, never the original register ABI.
extern void start_kernel(struct TaskFrame *frame);
extern void memblock_add(struct TaskFrame *frame);
// memblock_reserve() is a static __always_inline wrapper in
// include/linux/memblock.h; the symbol that exists is __memblock_reserve.
// Declaring the wrapper left an undefined symbol, which this link resolves to
// 0 without complaint, and the trampoline reported handler 0x0.
extern void __memblock_reserve(struct TaskFrame *frame);

// High-precision physical RAM scanner for QEMU DTB magic 0xD00DFEED
static uint64_t scan_qemu_dtb(void) {
    if (qemu_dtb_ptr) {
        _printk("[NEMO-BOOT] SUCCESS: Using preserved real QEMU DTB physical address: %px\n", (void *)qemu_dtb_ptr);
        return qemu_dtb_ptr;
    }

    _printk("[NEMO-BOOT] WARNING: no DTB pointer was passed in x0\n");
    return 0;
}

//===----------------------------------------------------------------------===//
// Core subsystems (memory, scheduling, threads) replacement overrides
//===----------------------------------------------------------------------===//

static volatile uint32_t nemo_pcpu_lock;

extern void early_init_dt_scan_nodes(struct TaskFrame *frame);

// dummy_percpu_var forces a minimum .data..percpu section size; without it
// the section is small enough that the linker truncates what the per-CPU
// machinery expects to find. It is referenced from nemo_start_kernel so
// nothing garbage collects it.
__attribute__((section(".data..percpu"))) char dummy_percpu_var[32768] = {0};

// get_core_id's per-CPU variable. The boot CPU's copies hold 0 from the
// template; a secondary's entry stores its number in its own.
__attribute__((section(".data..percpu"))) uint32_t nemo_core_index = 0;

#define NEMO_SCHEDULE_ORPHAN_REPORT_LIMIT 8
static unsigned long nemo_schedule_orphan_reports;

static uint32_t nemo_schedule_orphan_count;

//===----------------------------------------------------------------------===//
// Parking sleepers. A task that set a sleeping state is
// parked, not re-enqueued (that is a busy-poll), and only try_to_wake_up puts
// it back: Linux sleeps rely on it, e.g. kthread() must not run again until
// its creator wakes it.
//===----------------------------------------------------------------------===//

static unsigned long nemo_park_double;

// Where a sleeping task's continuation is kept: in the task, as __switch_to
// keeps a switched-out task's registers in thread.cpu_context. The port's
// switch saves no registers, so x21 holds it: only cpu_switch_to, which the
// port replaces, reads the callee-saved slots, and copy_thread zeroes it. A
// slot per task cannot run out, as a table did. Parking publishes it (release)
// and waking takes it with an exchange, so exactly one waker gets it; the
// ->__state handshake covers a waker that looks before it is published.
static inline struct TaskFrame **nemo_parked_slot(void *task) {
    return (struct TaskFrame **)((char *)task + NEMO_TASK_CPU_CONTEXT_OFFSET +
                                 NEMO_CPU_CONTEXT_X21_OFFSET);
}

// True when the continuation is parked and must not be enqueued. A second
// park is refused rather than lose the continuation that is there.
static bool nemo_park_continuation(void *task, struct TaskFrame *cont) {
    struct TaskFrame *expected = NULL;
    if (!__atomic_compare_exchange_n(nemo_parked_slot(task), &expected, cont,
                                     false, __ATOMIC_RELEASE,
                                     __ATOMIC_RELAXED)) {
        nemo_park_double++;
        return false;
    }
    nemo_this_core()->perf.park_live++;
    nemo_this_core()->perf.park++;
    return true;
}

// Two cores waking the same task must not both take the continuation.
static struct TaskFrame *nemo_unpark_continuation(void *task) {
    if (!task) return NULL;
    struct TaskFrame *c =
        __atomic_exchange_n(nemo_parked_slot(task), NULL, __ATOMIC_ACQUIRE);
    if (c) nemo_this_core()->perf.park_live--;
    return c;
}

// A task that exits while parked leaves its continuation in the table, and
// the idle net would later dispatch it against a task_struct Linux has
// reaped. Nothing else references the frame, so dropping it here is the whole
// cleanup. Counted, because a non-zero number means processes are being
// killed while blocked -- which is what a fatal signal to a sleeping task
// looks like -- and a growing one would mean the table leaks.
static unsigned long nemo_park_dropped;
static unsigned long nemo_park_in_atomic;

static void nemo_park_drop(void *task) {
    struct TaskFrame *cont = nemo_unpark_continuation(task);
    if (cont) {
        nemo_park_dropped++;
        slab_free_frame(cont);
    }
}

static unsigned long nemo_wake_mismatch;      /* state outside the wake mask */

// try_to_wake_up without the lock. The first fence is its smp_mb__after_
// spinlock: the caller's CONDITION=1 is seen before ->__state is read, or a
// sleeper's set_current_state and this read both miss the other's store.
// Then the waker clears ->__state and looks for a parked continuation, while
// the sleeper parks and re-reads ->__state, a fence on each side. Only a state
// in `mask` is woken (ttwu_state_match). Returns 1 only for a task woken:
// __wake_up_common counts it, and an awake waiter must not use up a wake-one.
static int nemo_wake_task(void *task, uint32_t mask) {
    nemo_this_core()->perf.wake++;
    if (task) {
        volatile uint32_t *sp = (volatile uint32_t *)
            ((char *)task + NEMO_TASK_STATE_OFFSET);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t st = *sp;
        if (st == 0u || !(st & mask) || (st & NEMO_TASK_DEAD)) {
            if (st != 0u) nemo_wake_mismatch++;
            return 0;
        }
        *sp = 0u;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    struct TaskFrame *cont = nemo_unpark_continuation(task);
    if (cont) {
        nemo_this_core()->perf.park_woken++;
        nemo_wake_runnable(task, cont);
    } else {
        nemo_this_core()->perf.wake_before_park++;
    }
    return 1;
}

// Interrupt sequences started against completed; a gap is the number still
// outstanding, which the old three-independent-frames dispatch could not see.
static unsigned long nemo_spin_samples;
static unsigned long nemo_irq_suspended;

// Per-core event-queue backlog; see dispatch_gic_irq.
static int32_t nemo_q_depth_max[8];
static unsigned long nemo_q_backlog[8];
static unsigned long nemo_q_backlog_max[8];

// signal_pending_state(state, p) (include/linux/sched/signal.h), with
// __fatal_signal_pending's test for SIGKILL.
static inline int nemo_signal_pending_state(uint32_t state, void *task) {
    if (!(state & (NEMO_TASK_INTERRUPTIBLE | NEMO_TASK_WAKEKILL)))
        return 0;
    unsigned long ti = __atomic_load_n(
        (unsigned long *)((char *)task + NEMO_TASK_TI_FLAGS_OFFSET),
        __ATOMIC_ACQUIRE);
    if (!(ti & (1UL << NEMO_TIF_SIGPENDING)))
        return 0;
    if (state & NEMO_TASK_INTERRUPTIBLE)
        return 1;
    unsigned long sig0 = *(volatile unsigned long *)((char *)task +
                                                     NEMO_TASK_PENDING_SIGNAL_OFFSET);
    return (sig0 >> (NEMO_SIGKILL - 1)) & 1UL;
}

#define NEMO_SM_NONE    0
#define NEMO_SM_PREEMPT 1
// nemoOS's own mode: a task whose group Linux has throttled, at its return
// to EL0 (nemo_throttle_switch).
#define NEMO_SM_THROTTLE 0x40
extern void rcu_note_context_switch(struct TaskFrame *frame);

static void nemo_switch_run_next(struct TaskFrame *unused);

//===----------------------------------------------------------------------===//
// CFS bandwidth. Throttling and unthrottling are Linux's;
// what 6.18 does with a throttled task is the scheduler's. Here the task is
// in no cfs_rq, so at its return to EL0 the event loop parks it in one limbo
// list for the system, and whoever unthrottles looks at it (nemo_limbo_poll).
// A task in the kernel is not stopped, as in 6.18.
//===----------------------------------------------------------------------===//

static void nemo_slab_free_block(void *p);
void __schedule(struct TaskFrame *frame);
static void **nemo_limbo;
static uint32_t nemo_limbo_n, nemo_limbo_cap, nemo_limbo_lock;
static unsigned long nemo_limbo_parked;

// Whether Linux has the task's cfs_rq on this CPU throttled, it or one
// above it (throttled_hierarchy).
bool nemo_task_throttled(void *task) {
    if (!task || NEMO_TASK_I32(task, NEMO_TASK_PRIO_OFFSET) < NEMO_MAX_RT_PRIO ||
        (NEMO_TASK_U32(task, NEMO_TASK_FLAGS_OFFSET) & NEMO_PF_EXITING))
        return false;
    char *cfs_rq = *(char *volatile *)((char *)task + NEMO_TASK_SE_CFS_RQ_OFFSET);
    return cfs_rq &&
           __atomic_load_n((int32_t *)(cfs_rq + NEMO_CFS_RQ_THROTTLE_COUNT_OFFSET),
                           __ATOMIC_RELAXED) > 0;
}

static uint64_t nemo_limbo_take(bool wait) {
    uint64_t daif = nemo_irq_save();
    while (__atomic_exchange_n(&nemo_limbo_lock, 1u, __ATOMIC_ACQUIRE)) {
        if (!wait) {
            nemo_irq_restore(daif);
            return UINT64_MAX;
        }
    }
    return daif;
}
static void nemo_limbo_give(uint64_t daif) {
    __atomic_store_n(&nemo_limbo_lock, 0u, __ATOMIC_RELEASE);
    nemo_irq_restore(daif);
}

// Tasks whose cfs_rq is no longer throttled, queued again: woken, as
// tg_unthrottle_up enqueues them with ENQUEUE_WAKEUP. Every return to EL0
// looks (el0.c), and the limbo is almost always empty: the look is a load,
// and the rest is out of line, where its frame -- the list it takes and
// the registers it saves -- is not set up for nothing on every syscall. The
// slow path leaves the list to another core that is already looking.
static void nemo_limbo_poll_slow(void);
void nemo_limbo_poll(void) {
    if (__atomic_load_n(&nemo_limbo_n, __ATOMIC_RELAXED))
        nemo_limbo_poll_slow();
}

__attribute__((noinline, cold))
static void nemo_limbo_poll_slow(void) {
    while (__atomic_load_n(&nemo_limbo_n, __ATOMIC_RELAXED)) {
        struct TaskFrame *out[16];
        uint32_t k = 0;
        uint64_t daif = nemo_limbo_take(false);
        if (daif == UINT64_MAX) return;
        for (uint32_t i = 0; i < nemo_limbo_n && k < 16;) {
            void *t = nemo_limbo[i];
            if (nemo_task_throttled(t)) { ++i; continue; }
            nemo_limbo[i] = nemo_limbo[--nemo_limbo_n];
            struct TaskFrame *c = nemo_unpark_continuation(t);
            if (c) out[k++] = c;
        }
        nemo_limbo_give(daif);
        for (uint32_t j = 0; j < k; ++j) nemo_runnable(out[j]);
        if (k < 16) return;
    }
}

// The task, off its CPU, into the limbo with its continuation parked. A task
// unthrottled before it was in the list is polled here: nobody else will look.
static void nemo_limbo_park(void *task, struct TaskFrame *cont) {
    if (!nemo_park_continuation(task, cont)) {
        nemo_runnable(cont);
        return;
    }
    uint64_t daif = nemo_limbo_take(true);
    if (nemo_limbo_n == nemo_limbo_cap) {
        uint32_t cap = nemo_limbo_cap ? 2 * nemo_limbo_cap : 64;
        void **list = slab_alloc_frame(cap * sizeof(void *));
        if (!list) {
            nemo_limbo_give(daif);
            _printk_sync("[NEMO-FATAL] no memory for the throttled tasks' limbo\n");
            for (;;) __asm__ volatile("wfe");
        }
        if (nemo_limbo) {
            __builtin_memcpy(list, nemo_limbo, nemo_limbo_n * sizeof(void *));
            nemo_slab_free_block(nemo_limbo);
        }
        nemo_limbo = list;
        nemo_limbo_cap = cap;
    }
    nemo_limbo[nemo_limbo_n++] = task;
    nemo_limbo_parked++;
    nemo_limbo_give(daif);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!nemo_task_throttled(task)) nemo_limbo_poll();
}

// The return to EL0 of a throttled task (el0.c): off the CPU into the limbo,
// and when it comes back, Linux's exit work again -- signals and work that
// came while it waited, as exit_to_user_mode_loop looks again after its
// schedule -- before the return is tried again. `ret` is that return.
extern void asm_exit_to_user_mode(struct TaskFrame *frame);
void nemo_throttle_switch(struct TaskFrame *ret, void *regs) {
    void *task = ret->virtual_task_struct;
    struct TaskFrame *exitw = nemo_call_frame(
        (const void *)asm_exit_to_user_mode,
        nemo_cps_frame_bytes((const void *)asm_exit_to_user_mode, 256), ret, task);
    struct TaskFrame *sched = exitw ? nemo_call_frame(
        (const void *)__schedule, nemo_cps_frame_bytes((const void *)__schedule, 256),
        exitw, task) : NULL;
    if (!sched) {
        _printk_sync("[NEMO-FATAL] throttle: no frame\n");
        for (;;) __asm__ volatile("wfe");
    }
    *(void **)((char *)exitw + 48) = regs;
    *(int32_t *)((char *)sched + 48) = NEMO_SM_THROTTLE;
    nemo_trampoline_direct(sched);
}

bool nemo_core_has_local_work(unsigned int core);
static uint32_t nemo_runq_len(unsigned int core);
// Whether a cfs_rq of the task's on this CPU, its own or one above, has run
// out of its quota: pick_task_fair's check_cfs_rq_runtime at each level
// would throttle it, and only the switch's put_prev_task makes that check
// here.
static bool nemo_task_runtime_out(void *task) {
    if (NEMO_TASK_I32(task, NEMO_TASK_PRIO_OFFSET) < NEMO_MAX_RT_PRIO) return false;
    for (char *se = (char *)task + NEMO_TASK_SE_OFFSET; se;
         se = *(char *volatile *)(se + NEMO_SE_PARENT_OFFSET)) {
        char *cfs_rq = *(char *volatile *)(se + NEMO_SE_CFS_RQ_OFFSET);
        if (cfs_rq && *(volatile int32_t *)(cfs_rq + NEMO_CFS_RQ_RUNTIME_ENABLED_OFFSET) &&
            *(volatile int64_t *)(cfs_rq + NEMO_CFS_RQ_RUNTIME_REMAINING_OFFSET) <= 0)
            return true;
    }
    return false;
}

// __schedule's pick when nothing else may run on this core: it picks the task
// that called, prev == next, with no switch. The run queue, inbox and event
// queue are empty, no real-time task elsewhere would be pulled here, and the
// task may still run here as this run queue's curr. Going through the idle
// task and a switch-in made each lone sched_yield two locked run-queue
// operations and a dispatch (LTP shm_test).
static bool nemo_schedule_keeps(void *task) {
    unsigned int core = get_core_id();
    if (nemo_task_runtime_out(task)) return false;
    if (!nemo_rq_tracks(core, task) ||
        NEMO_RQ_FIELD(nemo_cpu_rq(core), NEMO_RQ_CURR_OFFSET) != task)
        return false;
    if (nemo_runq_len(core) || nemo_core_has_local_work(core) || !nemo_task_allowed_on(task, core))
        return false;
    int32_t prio = NEMO_TASK_I32(task, NEMO_TASK_PRIO_OFFSET);
    return !nemo_rt_pullable(core, prio < NEMO_MAX_RT_PRIO ? prio : NEMO_MAX_RT_PRIO);
}

// The same with the request cleared before the look, as Linux clears it
// under the lock a waker takes: a wake-up queued before the look is seen
// there, and one after it finds the request clear and asks again. Cleared
// after the look, a wake-up between the two was lost until the tick. The
// fence pairs with the waker's (nemo_kick_idle).
static bool nemo_schedule_keeps_cleared(void *task) {
    nemo_clear_resched(task);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return nemo_schedule_keeps(task);
}

// __schedule(sched_mode at +48), which nemoOS replaces; every way in
// is Linux's own. After rcu_note_context_switch, a voluntary switch in a
// sleeping state blocks the task under the run-queue lock unless a signal can
// wake it (try_to_block_task): its continuation is parked, and ->__state is
// re-read after a fence, the sleeper's half of nemo_wake_task's handshake. A
// preempted or yielding task stays runnable, or goes where push_rt_task or a
// migration request (wake_cpu) sends it, placed by its lag there.
void __schedule(struct TaskFrame *frame) {
    void *task = frame->virtual_task_struct;
    int32_t mode = *(int32_t *)((char *)frame + 48);
    if (frame->state == 0) {
        struct TaskFrame *call = nemo_call_frame_below(frame,
            (const void *)rcu_note_context_switch,
            nemo_cps_frame_bytes((const void *)rcu_note_context_switch, 256),
            frame);
        if (!call) {
            _printk_sync("[NEMO-FATAL] __schedule: no frame\n");
            for (;;) __asm__ volatile("wfe");
        }
        frame->state = 1;
        *(int64_t *)((char *)call + 48) = (mode == NEMO_SM_PREEMPT);
        __attribute__((musttail)) return nemo_trampoline_direct(call);
    }
    if (frame->state == 1) {
        nemo_limbo_poll();
        uint32_t st = task ? *(volatile uint32_t *)((char *)task +
                                                    NEMO_TASK_STATE_OFFSET) : 0u;
        uint32_t want_block = (mode == NEMO_SM_NONE && st != 0u);
        if (mode == NEMO_SM_THROTTLE) want_block = NEMO_RQ_THROTTLE;
        if (!want_block && task && nemo_schedule_keeps_cleared(task)) {
            struct TaskFrame *parent = frame->parent_job;
            if (!frame->on_stack) slab_free_frame(frame);
            __attribute__((musttail)) return nemo_trampoline_direct(parent);
        }
        frame->state = 2;
        if (task && nemo_rq_tracks(get_core_id(), task)) {
            nemo_rqop_start(NEMO_RQ_SWITCH_OUT, task, frame, NULL, want_block, 0);
            return;
        }
        if (want_block && nemo_signal_pending_state(st, task)) {
            __atomic_store_n((uint32_t *)((char *)task + NEMO_TASK_STATE_OFFSET),
                             0u, __ATOMIC_RELAXED);
            want_block = 0;
        }
        frame->yield_val = want_block;
    }

    int blocked = (int)frame->yield_val;
    struct TaskFrame *parent = frame->parent_job;
    nemo_this_core()->perf.schedule++;
#define NEMO_SCHEDULE_DONE() \
    __attribute__((musttail)) return nemo_switch_run_next(NULL)
    if (!frame->on_stack) slab_free_frame(frame);
    if (task) nemo_clear_resched(task);
    if (parent && task && blocked == (int)NEMO_RQ_THROTTLE) {
        nemo_leave_cpu(parent);
        nemo_limbo_park(task, parent);
        NEMO_SCHEDULE_DONE();
    }
    if (parent && task && blocked) {
        uint32_t pc = *(volatile uint32_t *)((char *)task + 8);
        {
            if (pc) nemo_park_in_atomic++;
            nemo_leave_cpu(parent);
            if (nemo_park_continuation(task, parent)) {
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                uint32_t again = *(volatile uint32_t *)
                    ((char *)task + NEMO_TASK_STATE_OFFSET);
                if (again == 0u) {
                    struct TaskFrame *mine = nemo_unpark_continuation(task);
                    if (mine && nemo_psi_on()) {
                        nemo_this_core()->perf.park_withdrawn++;
                        nemo_wake_runnable(task, mine);
                        NEMO_SCHEDULE_DONE();
                    } else if (mine) {
                        nemo_this_core()->perf.park_withdrawn++;
                        parent = mine;
                    } else {
                        NEMO_SCHEDULE_DONE();
                    }
                } else {
                    NEMO_SCHEDULE_DONE();
                }
            }
        }
    }
    if (parent) {
        nemo_this_core()->perf.schedule_yields++;
        nemo_leave_cpu(parent);
        unsigned int here = get_core_id();
        unsigned int to = NEMO_NR_CPUS;
        unsigned int asked = nemo_task_wake_cpu(task);
        bool fair = *(volatile int32_t *)((char *)task + NEMO_TASK_PRIO_OFFSET) >= NEMO_MAX_RT_PRIO;
        if (!fair)
            to = nemo_rt_lowest(task, here);
        else if (asked != here && nemo_core_is_up((int)asked) &&
                 nemo_task_allowed_on(task, asked))
            to = asked;
        if (to < NEMO_NR_CPUS) {
            if (fair && !nemo_task_grouped(task)) {
                int64_t lag = nemo_moving_lag(here, task, false);
                *nemo_task_vkey_offset(task) +=
                    nemo_key_at_lag(task, to, lag) - nemo_task_vkey(task);
                *nemo_task_vlag_state(task) = NEMO_VLAG_PLACED;
            }
            nemo_runq_push(to, parent, fair);
            nemo_wake_preempt(to, task, parent, NULL);
        } else if (!nemo_task_allowed_on(task, here)) {
            nemo_runnable(parent);
        } else if (mode == NEMO_SM_PREEMPT) {
            nemo_runq_push_head(here, parent);
        } else {
            nemo_runq_push(here, parent, false);
        }
        NEMO_SCHEDULE_DONE();
    }
    if (nemo_schedule_orphan_reports++ < NEMO_SCHEDULE_ORPHAN_REPORT_LIMIT) {
        _printk_sync("[NEMO-FATAL] __schedule with no continuation: task=%p "
                     "dropped\n", task);
    }
    nemo_schedule_orphan_count++;
    NEMO_SCHEDULE_DONE();
#undef NEMO_SCHEDULE_DONE
}


// try_to_wake_up(p, state, wake_flags): putting a task back on a CPU, the
// other half of __schedule. NemoCPSPass splits Linux's out
// (splitSupportBoundary); every other way to wake a task is Linux's own and
// reaches it through here. Arguments are eight-byte slots from +48. Waking
// oneself, between setting a state and calling schedule(), only makes the
// task running, as Linux's does without the lock.
void try_to_wake_up(struct TaskFrame *frame) {
    struct TaskFrame *parent = frame->parent_job;
    void *p = *(void **)((char *)frame + 48);
    uint32_t mask = *(uint32_t *)((char *)frame + 56);
    if (!NEMO_EVENT_SCHED && p && p != frame->virtual_task_struct &&
        nemo_rq_tracks(get_core_id(), p)) {
        slab_free_frame(frame);
        nemo_rqop_start(NEMO_RQ_WAKE, p, parent, NULL, 0, mask);
        return;
    }
    int success = nemo_wake_task(p, mask);
    if (parent) parent->yield_val = success;
    if (!frame->on_stack) slab_free_frame(frame);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline_direct(parent);
    }
}

// cpu_startup_entry(state) is the boundary NemoCPSPass splits out,
// where a CPU becomes idle for good: PF_IDLE, cpuhp_online_idle(state), then
// while (1) do_idle(). The event loop is this port's idle, so the loop is the
// part replaced: the chain that led here ends and the core returns to the
// event loop. bringup_cpu waits for cpuhp_online_idle. The state is at +48;
// state 1 is the return from cpuhp_online_idle.
extern void cpuhp_online_idle(struct TaskFrame *frame);
void cpu_startup_entry(struct TaskFrame *frame) {
    if (frame->state == 0) {
        nemo_this_core()->idle_ready = 1;
        *(volatile uint32_t *)((char *)frame->virtual_task_struct +
                               NEMO_TASK_FLAGS_OFFSET) |= NEMO_PF_IDLE;
        struct TaskFrame *call = nemo_call_frame(
            (const void *)cpuhp_online_idle,
            nemo_cps_frame_bytes((const void *)cpuhp_online_idle, 256), frame,
            frame->virtual_task_struct);
        if (!call) {
            _printk_sync("[NEMO-FATAL] cpu_startup_entry: no frame\n");
            for (;;) __asm__ volatile("wfe");
        }
        frame->state = 1;
        *(int64_t *)((char *)call + 48) = *(int32_t *)((char *)frame + 48);
        __attribute__((musttail)) return nemo_trampoline(call);
    }
    while (frame) {
        struct TaskFrame *parent = nemo_frame_parent(frame);
        slab_free_frame(frame);
        frame = parent;
    }
}

// The event loop's idle is this CPU's idle loop, and Linux's owes RCU
// something: default_idle_call brackets the wait with ct_idle_enter and
// ct_idle_exit, so RCU sees an idle CPU as quiescent; without it no grace
// period can end once more than one CPU exists. Interrupts are
// unmasked across the wait; their irq_enter is how RCU hears of them. Only
// from the CPU's first cpu_startup_entry, when Linux starts its idle loop.
extern void ct_idle_enter(struct TaskFrame *frame);
extern void ct_idle_exit(struct TaskFrame *frame);

// With NO_HZ_IDLE, /proc/stat's idle time is what these two accumulate: a
// CPU that never calls them reads as busy for every second it waits. They
// enable interrupts themselves, so they run unmasked, outside the RCU bracket.
extern void tick_nohz_idle_enter(struct TaskFrame *frame);
extern void tick_nohz_idle_exit(struct TaskFrame *frame);

static void nemo_run_as_idle(void (*fn)(struct TaskFrame *), unsigned int core) {
    struct TaskFrame *f = nemo_call_frame(
        (const void *)fn, nemo_cps_frame_bytes((const void *)fn, 256), NULL,
        nemo_core_idle(core));
    if (!f) {
        _printk_sync("[NEMO-FATAL] idle: no frame\n");
        for (;;) __asm__ volatile("wfe");
    }
    nemo_cps_call(nemo_trampoline, f);
}

// The same, interrupts masked, from the top of a block of this core's own:
// the chain's calls push below it rather than taking heap frames (ct_idle_
// enter and ct_idle_exit, at every idle entry and exit). Not the idle task's
// stack, which still holds the boot or bring-up chain when the core first
// idles. THREAD_SIZE-aligned, as the pass's room test needs.
static void nemo_chain_end(struct TaskFrame *frame, int64_t r0);
static void nemo_run_as_idle_masked(void (*fn)(struct TaskFrame *), unsigned int core) {
    void *idle = nemo_core_idle(core);
    struct TaskFrame *end = (struct TaskFrame *)
        ((((uintptr_t)nemo_core_of(core)->idle_call_area + NEMO_THREAD_SIZE - 1) &
          ~(uintptr_t)(NEMO_THREAD_SIZE - 1)) + NEMO_THREAD_SIZE - 64);
    end->handler = (void (*)(void *))nemo_chain_end;
    end->parent_job = NULL;
    end->state = 0;
    end->on_stack = 1;
    end->virtual_task_struct = idle;
    end->yield_val = 0;
    unsigned long size = (nemo_cps_frame_bytes((const void *)fn, 256) + 15UL) & ~15UL;
    struct TaskFrame *f = (struct TaskFrame *)(((uintptr_t)end - size) & ~(uintptr_t)15);
    f->handler = (void (*)(void *))fn;
    f->parent_job = end;
    f->state = 0;
    f->on_stack = 1;
    f->virtual_task_struct = idle;
    f->yield_val = 0;
    nemo_cps_call(nemo_trampoline, f);
}

// The parent of a chain started on a stack of nemoOS's own: its first frame
// returns into this and the chain ends, back in whoever started it. A frame
// with no parent would be released to the slab it never came from.
static void nemo_chain_end(struct TaskFrame *frame, int64_t r0) {
    (void)frame;
    (void)r0;
}

static bool nemo_core_has_work(unsigned int core);

static void nemo_cpu_dead(unsigned int c);
extern const unsigned long __cpu_online_mask[];
// The event loop spins before it sleeps: work arriving within
// the core's window is found with no exit from WFI, which costs microseconds
// under a hypervisor. Meanwhile the core is `idling` 3: idle to placement, so a
// woken task is queued here, and awake to kicks, so no IPI is sent. It looks
// about once a microsecond, off the cache lines busy cores write, and still
// sleeps once the window ends. Whether work came.
#define NEMO_IDLE_POLL_NS 100000ULL
#define NEMO_IDLING_POLL 3u
static uint64_t nemo_cnt_freq(void);

// Counter ticks in nanoseconds: a 128-bit multiply by the nanoseconds per
// tick times 2^32, kept from the first call, so an interval of minutes does
// not overflow, and no division -- the switch path made a dozen a pipe round
// trip.
static inline uint64_t nemo_ticks_ns(uint64_t ticks) {
    static uint64_t mult;
    if (!mult) mult = (1000000000ULL << 32) / nemo_cnt_freq();
    return (uint64_t)(((unsigned __int128)ticks * mult) >> 32);
}

// Nanoseconds from `at`, a counter reading another core may have taken, to
// `now`: zero when that core's counter reads ahead of this one's, as each
// vCPU's may under a hypervisor. Taken unsigned, the difference wrapped to
// minutes, and woken tasks were placed that far ahead.
static inline uint64_t nemo_ns_since(uint64_t at, uint64_t now) {
    int64_t d = (int64_t)(now - at);
    return d > 0 ? nemo_ticks_ns((uint64_t)d) : 0;
}
static bool nemo_idle_poll(unsigned int c, uint64_t window_ns) {
    if (!window_ns) return false;
    uint64_t f = nemo_cnt_freq(), now = nemo_runq_now();
    uint64_t end = now + window_ns * f / 1000000000ULL, step = f / 1000000 + 1;
    __atomic_store_n(&nemo_core_of(c)->ctx.idling, NEMO_IDLING_POLL, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (;;) {
        if (nemo_core_has_work(c)) break;
        if (now >= end) return false;
        for (uint64_t next = now + step; (now = nemo_runq_now()) < next;)
            __asm__ volatile("yield");
    }
    __atomic_store_n(&nemo_core_of(c)->ctx.idling, 0u, __ATOMIC_RELAXED);
    return true;
}

// Each core's window adapts as Linux's haltpoll governor's does: an idle
// period that outlasted the window but not NEMO_IDLE_POLL_NS grows it, one
// past that bound halves it. A core woken by timers a millisecond apart then
// stops spending 100 us of each period polling, and one woken microseconds apart keeps its window.
#define NEMO_IDLE_POLL_START_NS 10000ULL
static void nemo_idle_adapt(unsigned int c, uint64_t idle_ticks) {
    uint64_t idle_ns = nemo_ticks_ns(idle_ticks);
    uint64_t w = nemo_core_of(c)->idle_window_ns;
    if (idle_ns > NEMO_IDLE_POLL_NS)
        w = w / 2 < NEMO_IDLE_POLL_START_NS ? 0 : w / 2;
    else if (idle_ns > w)
        w = !w ? NEMO_IDLE_POLL_START_NS : w * 2 > NEMO_IDLE_POLL_NS ? NEMO_IDLE_POLL_NS : w * 2;
    nemo_core_of(c)->idle_window_ns = w;
}

// Idle as Linux's do_idle is idle: a CPU taken offline reports itself dead;
// otherwise tell the tick code and RCU once each, wait until there is work,
// undo both: doing it at every wake made idle cores contend with busy ones.
// The wait is cpu_do_idle's wfi with interrupts masked, a pending one taken
// between waits. wfe woke for every enqueue and under TCG not at all, so idle
// vCPUs spun; work for this core comes with an IPI (nemo_kick_idle), other
// work waits for the tick.
void nemo_cpu_idle(int core) {
    unsigned int c = (unsigned int)core;
    if (!nemo_core_of(c)->idle_ready) {
        __asm__ volatile("wfe");
        return;
    }
    if (!((__atomic_load_n(&__cpu_online_mask[0], __ATOMIC_ACQUIRE) >> c) & 1UL)) {
        nemo_cpu_dead(c);
        return;
    }
    uint64_t idle_from = nemo_runq_now();
    __atomic_store_n(&nemo_core_of(c)->idle_since, idle_from, __ATOMIC_RELAXED);
    if (nemo_idle_poll(c, nemo_core_of(c)->idle_window_ns)) {
        __atomic_store_n(&nemo_core_of(c)->idle_since, 0u, __ATOMIC_RELAXED);
        return;
    }
    nemo_run_as_idle(tick_nohz_idle_enter, c);
    __asm__ volatile("msr daifset, #3" ::: "memory");
    nemo_run_as_idle_masked(ct_idle_enter, c);
    for (;;) {
        __atomic_store_n(&nemo_core_of(c)->ctx.idling, 1u, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (nemo_core_has_work(c)) break;
        __asm__ volatile("dsb sy\n\twfi\n\tmsr daifclr, #3\n\tisb\n\tmsr daifset, #3"
                         ::: "memory");
    }
    __atomic_store_n(&nemo_core_of(c)->ctx.idling, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&nemo_core_of(c)->idle_since, 0u, __ATOMIC_RELAXED);
    nemo_core_of(c)->idle_ended = nemo_runq_now();
    nemo_core_of(c)->idle_last_ticks = nemo_core_of(c)->idle_ended - idle_from;
    nemo_idle_adapt(c, nemo_runq_now() - idle_from);
    nemo_run_as_idle_masked(ct_idle_exit, c);
    __asm__ volatile("msr daifclr, #3" ::: "memory");
    nemo_run_as_idle(tick_nohz_idle_exit, c);
}



// The frame heap's bump cursor.
static void *volatile dynamic_heap_ptr = NULL;

// The bump allocator's current top, for the arena-occupancy line in the
// anomaly report. dynamic_heap_ptr is static and declared after that report.
unsigned long nemo_heap_high_water(void);

static unsigned long dynamic_heap_end = 0;


void *nemo_dynamic_alloc_page_aligned(unsigned long size);

#define NEMO_PAGE_ORDER_MAX 12
// ASCII "NEMOFREE": the mark of a free page.
#define NEMO_PAGE_FREE_MAGIC 0x4E454D4F46524545UL
static void *nemo_page_free_list[NEMO_PAGE_ORDER_MAX];
// Buddy coalescing: without it every freed page is an
// order-0 singleton and nothing larger than a page can be served. The lists
// are doubly linked so a buddy is unlinked without a walk, and the bitmap, one
// bit per frame-heap page, is the authority on whether a block is free:
// NEMO_PAGE_FREE_MAGIC can match by chance, and a merge must not hand out live
// memory. Free page layout: word[0] next, word[1] NEMO_PAGE_FREE_MAGIC,
// word[2] the block's order (trusted only when the bit is set), word[3] prev.
#define NEMO_PAGE_TOTAL (NEMO_HEAP_BYTES >> 12)
static unsigned long nemo_page_free_bits[NEMO_PAGE_TOTAL / 64];
static unsigned long nemo_page_splits;
static unsigned long nemo_page_runs[NEMO_PAGE_ORDER_MAX];

static inline unsigned long nemo_page_index(unsigned long backing) {
    return (backing - (unsigned long)get_free_ram_start()) >> 12;
}
static inline void nemo_page_mark_free(unsigned long backing) {
    unsigned long i = nemo_page_index(backing);
    nemo_page_free_bits[i >> 6] |= 1UL << (i & 63u);
}
static inline void nemo_page_mark_used(unsigned long backing) {
    unsigned long i = nemo_page_index(backing);
    nemo_page_free_bits[i >> 6] &= ~(1UL << (i & 63u));
}

// Insert at the head of its order's doubly-linked list and record the order
// in the block, so a buddy can be tested without walking anything.
static inline void nemo_page_list_insert(unsigned long backing,
                                         unsigned int order) {
    unsigned long *b = (unsigned long *)backing;
    void *head = nemo_page_free_list[order];
    b[0] = (unsigned long)head;
    b[1] = NEMO_PAGE_FREE_MAGIC;
    b[2] = order;
    b[3] = 0UL;
    if (head) ((unsigned long *)head)[3] = backing;
    nemo_page_free_list[order] = (void *)backing;
    nemo_page_runs[order]++;
    nemo_page_mark_free(backing);
}

static inline void nemo_page_list_remove(unsigned long backing,
                                         unsigned int order) {
    unsigned long *b = (unsigned long *)backing;
    unsigned long next = b[0];
    unsigned long prev = b[3];
    if (prev) ((unsigned long *)prev)[0] = next;
    else nemo_page_free_list[order] = (void *)next;
    if (next) ((unsigned long *)next)[3] = prev;
    b[1] = 0UL;
    if (nemo_page_runs[order]) nemo_page_runs[order]--;
    nemo_page_mark_used(backing);
}
// Pages actually on the free lists, from the per-order run counts that insert
// and remove maintain. Freed minus reused is not a page count: a merge removes
// two blocks and inserts one, and a split inserts several for one reuse.
static unsigned long nemo_page_free_pages(void) {
    unsigned long total = 0;
    for (unsigned int o = 0; o < NEMO_PAGE_ORDER_MAX; ++o)
        total += nemo_page_runs[o] << o;
    return total;
}

static unsigned long nemo_page_freed_count;
static unsigned long nemo_page_reused_count;

#define NEMO_OBJ_HEADER 16UL
// Class granularity stays fine where the allocations are: exact to 16 bytes up
// to 64 KiB, 4 KiB steps to 1 MiB, 64 KiB steps to 16 MiB. A knee at 4 KiB
// doubled the two dominant requests, just over 4 KiB and just over 256 KiB,
// and rounding waste beat reuse. The table costs 36 KiB of BSS.
#define NEMO_OBJ_TINY_MAX 65536UL
#define NEMO_OBJ_MID_MAX 1048576UL
#define NEMO_OBJ_BIG_MAX 16777216UL
#define NEMO_OBJ_TINY_CLASSES (NEMO_OBJ_TINY_MAX / 16UL)
#define NEMO_OBJ_MID_CLASSES  ((NEMO_OBJ_MID_MAX - NEMO_OBJ_TINY_MAX) / 4096UL)
#define NEMO_OBJ_BIG_CLASSES  ((NEMO_OBJ_BIG_MAX - NEMO_OBJ_MID_MAX) / 65536UL)
#define NEMO_OBJ_CLASSES \
    (NEMO_OBJ_TINY_CLASSES + NEMO_OBJ_MID_CLASSES + NEMO_OBJ_BIG_CLASSES + 1UL)
// ASCII "NEMO" and "FREE": the tags of a live and of a free object.
#define NEMO_OBJ_TAG_LIVE 0x4E454D4FUL
#define NEMO_OBJ_TAG_FREE 0x46524545UL

static void *nemo_obj_free_list[NEMO_OBJ_CLASSES];
// When the bump cursor runs out, objects fall back to carving from pages that
// the page free list is holding. Section 2.37: a suite run ended with a
// 240-byte allocation failing while 152,599 reclaimed pages -- 625 MB -- sat
// parked on those lists. Both halves of the heap were reclaiming correctly and
// neither could touch the other's memory, which is the actual reason the run
// ended. Pages are the larger and more numerous freed unit, so they are the
// reservoir; the reverse direction would need coalescing and is not worth it.
static unsigned long nemo_obj_chunk_ptr;
static unsigned long nemo_obj_chunk_end;
static unsigned long nemo_obj_chunk_count;
static unsigned long nemo_obj_chunk_bytes;
static unsigned long nemo_obj_chunk_wasted;
static unsigned long nemo_take_pages_from_list(unsigned int order);
void *nemo_object_alloc_aligned(unsigned long size, unsigned long align);
static unsigned long nemo_obj_freed_count;
static unsigned long nemo_obj_reused_count;
static unsigned long nemo_obj_free_rejected;
static unsigned long nemo_obj_unclassified;
static unsigned long nemo_obj_double_free;
static unsigned long nemo_obj_live_bytes;
// Live objects per size class, counted where live_bytes is: the aggregate
// alone does not say which class holds the memory.
static unsigned long nemo_obj_live_count[NEMO_OBJ_CLASSES];
static unsigned long nemo_obj_class_size(unsigned long klass);
static unsigned long nemo_obj_reused_bytes;

// Heap accounting. This predates both reclamation paths, when "bytes handed
// out" was also "bytes gone"; the size profile is what identified which
// allocation sites were worth reclaiming first, pages in section 2.30 and
// objects in 2.37. Totals below are still cumulative, so read them against
// the reuse counters rather than as a live figure. Kept rather than removed with
// the investigation because "processes before exhaustion" is the regression
// metric for reclamation work.
#define NEMO_HEAP_BUCKETS 32
static unsigned long nemo_heap_bucket_bytes[NEMO_HEAP_BUCKETS];
static unsigned long nemo_heap_bucket_count[NEMO_HEAP_BUCKETS];
static unsigned long nemo_heap_total_bytes;
static unsigned long nemo_heap_total_count;

// The arenas nemoOS sizes itself report each time their use doubles past a
// floor, so a run's serial log says how much of each it needed: the frame
// heap's bump cursor never moves back, so its total is its high water.
static unsigned long nemo_heap_reported = 1UL << 20;
static void nemo_heap_account(unsigned long size) {
    unsigned int bucket = size ? (63u - (unsigned int)__builtin_clzl(size)) : 0u;
    if (bucket >= NEMO_HEAP_BUCKETS) bucket = NEMO_HEAP_BUCKETS - 1;
    nemo_heap_bucket_bytes[bucket] += size;
    nemo_heap_bucket_count[bucket]++;
    nemo_heap_total_bytes += size;
    nemo_heap_total_count++;
    if (nemo_heap_total_bytes >= nemo_heap_reported) {
        nemo_heap_reported <<= 1;
        _printk_sync("[NEMO-ARENA] frame heap: %lu KiB of %lu\n",
                     nemo_heap_total_bytes >> 10, NEMO_HEAP_BYTES >> 10);
    }
}

// Alignment is a property of where an allocation starts, not of how big it is.
// Padding the request instead -- nemo_alloc_pages_exact asked for size + 4095
// and then rounded the pointer up -- made every order-0 page cost 8192 bytes
// out of a heap that never frees, so half of the dominant allocation class was
// being discarded. Bumping to an aligned offset costs the gap only when the
// cursor is not already aligned, and consecutive page allocations keep it
// aligned. See
static void *nemo_dynamic_alloc_aligned(unsigned long size,
                                        unsigned long align);
// The object path has a fallback -- it carves from parked pages -- so a bump
// failure there is a routine, recoverable event, not an error. Reporting it
// printed a full [HEAP] report on every one of them, and that report now walks
// the whole page free list, which is a quarter of a million entries. 169 of
// those in one run is what made the suite look stalled. Report only when the
// caller has nowhere left to go.
static void *nemo_dynamic_alloc_quiet(unsigned long size, unsigned long align);

// nemoOS's own heap (frames' backing, Support objects): the bump cursor is a
// CAS, but the size-class free lists, the current chunk and the page lists
// are plain loads and stores, written for one core -- which is all this port
// ever ran on under QEMU until the other CPUs were brought up. One lock
// covers them, with interrupts masked (an interrupt chain allocates too) and
// re-entrant on its owning core, because the allocator calls itself: object
// -> bump -> page lists.
static volatile uint32_t nemo_heap_owner = 0xFFFFFFFFu;
static uint32_t nemo_heap_depth;

static uint64_t nemo_heap_lock(void) {
    uint64_t daif = nemo_irq_save();
    uint32_t me = get_core_id();
    if (__atomic_load_n(&nemo_heap_owner, __ATOMIC_RELAXED) == me) {
        nemo_heap_depth++;
        return daif;
    }
    uint32_t expected;
    NEMO_PERF(heap_lock);
    do {
        expected = 0xFFFFFFFFu;
        NEMO_PERF(heap_spin);
    } while (!__atomic_compare_exchange_n(&nemo_heap_owner, &expected, me,
                                          true, __ATOMIC_ACQUIRE,
                                          __ATOMIC_RELAXED));
    nemo_heap_depth = 1;
    return daif;
}

static void nemo_heap_unlock(uint64_t daif) {
    if (--nemo_heap_depth == 0)
        __atomic_store_n(&nemo_heap_owner, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    nemo_irq_restore(daif);
}

static void *nemo_object_alloc_unlocked(unsigned long size);
static void nemo_object_free_unlocked(void *ptr);
static void *nemo_object_alloc_aligned_unlocked(unsigned long size,
                                                unsigned long align);
static void *nemo_dynamic_alloc_reported_unlocked(unsigned long size,
                                                  unsigned long align,
                                                  bool report);

static void *nemo_object_alloc(unsigned long size) {
    uint64_t f = nemo_heap_lock();
    void *p = nemo_object_alloc_unlocked(size);
    nemo_heap_unlock(f);
    return p;
}

void nemo_object_free(void *ptr) {
    uint64_t f = nemo_heap_lock();
    nemo_object_free_unlocked(ptr);
    nemo_heap_unlock(f);
}

void *nemo_object_alloc_aligned(unsigned long size, unsigned long align) {
    uint64_t f = nemo_heap_lock();
    void *p = nemo_object_alloc_aligned_unlocked(size, align);
    nemo_heap_unlock(f);
    return p;
}

static void *nemo_dynamic_alloc_reported(unsigned long size,
                                         unsigned long align, bool report) {
    uint64_t f = nemo_heap_lock();
    void *p = nemo_dynamic_alloc_reported_unlocked(size, align, report);
    nemo_heap_unlock(f);
    return p;
}

static unsigned long nemo_obj_class_of(unsigned long size) {
    if (size <= NEMO_OBJ_TINY_MAX) return (size + 15UL) / 16UL;
    if (size <= NEMO_OBJ_MID_MAX) {
        return NEMO_OBJ_TINY_CLASSES +
               (size - NEMO_OBJ_TINY_MAX + 4095UL) / 4096UL;
    }
    if (size <= NEMO_OBJ_BIG_MAX) {
        return NEMO_OBJ_TINY_CLASSES + NEMO_OBJ_MID_CLASSES +
               (size - NEMO_OBJ_MID_MAX + 65535UL) / 65536UL;
    }
    return 0UL;
}

static unsigned long nemo_obj_class_size(unsigned long klass) {
    if (klass <= NEMO_OBJ_TINY_CLASSES) return klass * 16UL;
    if (klass <= NEMO_OBJ_TINY_CLASSES + NEMO_OBJ_MID_CLASSES) {
        return NEMO_OBJ_TINY_MAX +
               (klass - NEMO_OBJ_TINY_CLASSES) * 4096UL;
    }
    return NEMO_OBJ_MID_MAX +
           (klass - NEMO_OBJ_TINY_CLASSES - NEMO_OBJ_MID_CLASSES) * 65536UL;
}

// Only ever reached after the bump cursor is exhausted, so ordinary operation
// is untouched. It asks for a 64 KiB arena (or the object's own order), not
// just the object: nemo_take_pages_from_list splits, and an exact order would
// switch chunks at every object. The outgoing chunk's tail is abandoned,
// bounded by one allocation per switch and counted.
static void *nemo_obj_carve(unsigned long need) {
    if (nemo_obj_chunk_ptr &&
        nemo_obj_chunk_end - nemo_obj_chunk_ptr >= need) {
        void *p = (void *)nemo_obj_chunk_ptr;
        nemo_obj_chunk_ptr += need;
        return p;
    }

    unsigned int order = 0;
    while (((4096UL << order) < need) && order + 1U < NEMO_PAGE_ORDER_MAX)
        order++;
    unsigned int want = order > 4u ? order : 4u;
    unsigned long backing = 0;
    unsigned int got = order;
    for (unsigned int o = want; ; --o) {
        backing = nemo_take_pages_from_list(o);
        if (backing) { got = o; break; }
        if (o == order) break;
    }
    if (!backing) return NULL;

    unsigned long size = (1UL << got) * 4096UL;
    if (size < need) return NULL;

    if (nemo_obj_chunk_ptr)
        nemo_obj_chunk_wasted += nemo_obj_chunk_end - nemo_obj_chunk_ptr;
    nemo_obj_chunk_ptr = backing + need;
    nemo_obj_chunk_end = backing + size;
    nemo_obj_chunk_count++;
    nemo_obj_chunk_bytes += size;
    return (void *)backing;
}

// A block too large to classify is handed out unreclaimable but still gets a
// header, carrying class 0, so a later kfree refuses it rather than reading
// what the previous allocation left below the payload. A reused block is
// zeroed, since nemo_dynamic_alloc hands out zeroed memory and callers rely on
// it, and counted live because free subtracts. Bump exhausted with no parked
// pages left falls to the reporting allocator.
static void *nemo_object_alloc_unlocked(unsigned long size) {
    if (size == 0UL) size = 16UL;
    unsigned long klass = nemo_obj_class_of(size);
    if (klass == 0UL || klass >= NEMO_OBJ_CLASSES) {
        nemo_obj_unclassified++;
        void *raw = nemo_dynamic_alloc_aligned(size + NEMO_OBJ_HEADER, 16UL);
        if (!raw) return NULL;
        ((unsigned long *)raw)[0] = (NEMO_OBJ_TAG_LIVE << 32);
        ((unsigned long *)raw)[1] = 0UL;
        return (unsigned char *)raw + NEMO_OBJ_HEADER;
    }
    unsigned long block = nemo_obj_class_size(klass);

    void *reuse = nemo_obj_free_list[klass];
    if (reuse) {
        unsigned long *hdr = (unsigned long *)reuse;
        nemo_obj_free_list[klass] = (void *)hdr[1];
        hdr[0] = (NEMO_OBJ_TAG_LIVE << 32) | klass;
        hdr[1] = 0UL;
        unsigned char *payload = (unsigned char *)reuse + NEMO_OBJ_HEADER;
        for (unsigned long i = 0; i < block; ++i) payload[i] = 0;
        nemo_obj_reused_count++;
        nemo_obj_reused_bytes += block;
        nemo_obj_live_bytes += block;
    if (klass < NEMO_OBJ_CLASSES) nemo_obj_live_count[klass]++;
        return payload;
    }

    void *base = nemo_dynamic_alloc_quiet(block + NEMO_OBJ_HEADER, 16UL);
    if (!base) {
        base = nemo_obj_carve(block + NEMO_OBJ_HEADER);
        if (!base) {
            return nemo_dynamic_alloc_aligned(block + NEMO_OBJ_HEADER, 16UL);
        }
    }
    unsigned long *hdr = (unsigned long *)base;
    hdr[0] = (NEMO_OBJ_TAG_LIVE << 32) | klass;
    hdr[1] = 0UL;
    nemo_obj_live_bytes += block;
    if (klass < NEMO_OBJ_CLASSES) nemo_obj_live_count[klass]++;
    return (unsigned char *)base + NEMO_OBJ_HEADER;
}

// Refuses anything not ours -- a static, a vmalloc-looking address, a pointer
// into the middle of a block -- which is the point of the header. hdr[1] is
// the header's distance from the block base while live (zero on the plain
// path, non-zero for an alignment-padded one) and the free-list link once
// free; the tag says which.
static void nemo_object_free_unlocked(void *ptr) {
    if (!ptr) return;
    ptr = nemo_unlin(ptr);
    unsigned long addr = (unsigned long)ptr;
    if (addr & 15UL) { nemo_obj_free_rejected++; return; }

    unsigned long heap_start = (unsigned long)get_free_ram_start();
    unsigned long heap_top =
        (unsigned long)__atomic_load_n(&dynamic_heap_ptr, __ATOMIC_ACQUIRE);
    if (addr < heap_start + NEMO_OBJ_HEADER || addr >= heap_top) {
        nemo_obj_free_rejected++;
        return;
    }

    unsigned long *hdr = (unsigned long *)(addr - NEMO_OBJ_HEADER);
    unsigned long tag = hdr[0] >> 32;
    unsigned long klass = hdr[0] & 0xFFFFFFFFUL;
    if (tag == NEMO_OBJ_TAG_FREE) { nemo_obj_double_free++; return; }
    if (tag != NEMO_OBJ_TAG_LIVE || klass == 0UL ||
        klass >= NEMO_OBJ_CLASSES) {
        nemo_obj_free_rejected++;
        return;
    }

    unsigned long base = (unsigned long)hdr - hdr[1];
    if (base < heap_start || base > (unsigned long)hdr) {
        nemo_obj_free_rejected++;
        return;
    }
    unsigned long *bhdr = (unsigned long *)base;
    bhdr[0] = (NEMO_OBJ_TAG_FREE << 32) | klass;
    bhdr[1] = (unsigned long)nemo_obj_free_list[klass];
    nemo_obj_free_list[klass] = (void *)bhdr;
    nemo_obj_freed_count++;
    nemo_obj_live_bytes -= nemo_obj_class_size(klass);
    if (klass < NEMO_OBJ_CLASSES && nemo_obj_live_count[klass])
        nemo_obj_live_count[klass]--;
}

// kmem_cache hands out a pointer aligned inside its block, so the header goes
// immediately below the aligned payload with its distance from the base,
// which costs the plain path nothing (distance zero). A fresh block is block +
// HEADER as the plain path allocates: both share one free list, and a smaller
// block would overrun by the 16 bytes the plain path puts its payload above
// the base. A reused block is counted live because free subtracts.
static void *nemo_object_alloc_aligned_unlocked(unsigned long size, unsigned long align) {
    if (align <= 16UL) return nemo_object_alloc(size);
    if (size == 0UL) size = 16UL;

    unsigned long need = size + align + NEMO_OBJ_HEADER;
    unsigned long klass = nemo_obj_class_of(need);
    if (klass == 0UL || klass >= NEMO_OBJ_CLASSES) {
        nemo_obj_unclassified++;
        void *raw = nemo_dynamic_alloc_aligned(need, align);
        if (!raw) return NULL;
        unsigned long pay =
            ((unsigned long)raw + NEMO_OBJ_HEADER + align - 1UL) &
            ~(align - 1UL);
        ((unsigned long *)(pay - NEMO_OBJ_HEADER))[0] =
            (NEMO_OBJ_TAG_LIVE << 32);
        ((unsigned long *)(pay - NEMO_OBJ_HEADER))[1] = 0UL;
        return (void *)pay;
    }
    unsigned long block = nemo_obj_class_size(klass);

    unsigned long base;
    void *reuse = nemo_obj_free_list[klass];
    if (reuse) {
        nemo_obj_free_list[klass] = (void *)((unsigned long *)reuse)[1];
        base = (unsigned long)reuse;
        nemo_obj_reused_count++;
        nemo_obj_reused_bytes += block;
        nemo_obj_live_bytes += block;
    if (klass < NEMO_OBJ_CLASSES) nemo_obj_live_count[klass]++;
    } else {
        void *fresh = nemo_dynamic_alloc_quiet(block + NEMO_OBJ_HEADER, 16UL);
        if (!fresh) fresh = nemo_obj_carve(block + NEMO_OBJ_HEADER);
        if (!fresh)
            fresh = nemo_dynamic_alloc_aligned(block + NEMO_OBJ_HEADER, 16UL);
        if (!fresh) return NULL;
        base = (unsigned long)fresh;
        nemo_obj_live_bytes += block;
    if (klass < NEMO_OBJ_CLASSES) nemo_obj_live_count[klass]++;
    }

    unsigned long payload =
        (base + NEMO_OBJ_HEADER + align - 1UL) & ~(align - 1UL);
    unsigned long *hdr = (unsigned long *)(payload - NEMO_OBJ_HEADER);
    hdr[0] = (NEMO_OBJ_TAG_LIVE << 32) | klass;
    hdr[1] = (payload - NEMO_OBJ_HEADER) - base;

    unsigned char *out = (unsigned char *)payload;
    for (unsigned long i = 0; i < size; ++i) out[i] = 0;
    return out;
}

void *nemo_dynamic_alloc(unsigned long size) {
    return nemo_lin(nemo_object_alloc(size));
}

void *nemo_dynamic_alloc_frame_backing(unsigned long size);

static void *nemo_dynamic_alloc_reported(unsigned long size,
                                         unsigned long align, bool report);

static void *nemo_dynamic_alloc_aligned(unsigned long size,
                                        unsigned long align) {
    return nemo_dynamic_alloc_reported(size, align, true);
}

static void *nemo_dynamic_alloc_quiet(unsigned long size, unsigned long align) {
    return nemo_dynamic_alloc_reported(size, align, false);
}

// The bump cursor up to nemo_heap_limit(), not memblock_end_of_DRAM(), which is
// CPS-transformed and takes a TaskFrame; past the limit is Linux's buddy
// allocator. The heap is inside the image, so nothing in it is
// skipped. When it is exhausted, a page-sized, page-aligned request takes a
// freed page from the buddy lists. A reported failure prints align and the
// page list's head, which tell an object block from a page request.
static void *nemo_dynamic_alloc_reported_unlocked(unsigned long size,
                                                  unsigned long align,
                                                  bool report) {
    if (align < 16UL) align = 16UL;
    if (dynamic_heap_end == 0) {
        dynamic_heap_end = nemo_heap_limit();
    }

    if (dynamic_heap_ptr == NULL) {
        void *expected = NULL;
        void *desired = get_free_ram_start();
        __atomic_compare_exchange_n(&dynamic_heap_ptr, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }

    size = (size + 15) & ~15UL;
    bool chain = nemo_chain_alloc[get_core_id()] != 0;
    unsigned long end = chain ? dynamic_heap_end - NEMO_HEAP_RESERVE : dynamic_heap_end;

    while (1) {
        void *current =
            __atomic_load_n(&dynamic_heap_ptr, __ATOMIC_ACQUIRE);
        unsigned long offset = (unsigned long)current;

        offset = (offset + align - 1) & ~(align - 1);

        if (offset > end || size > end - offset) {
            if (align <= 4096UL && size <= 4096UL) {
                unsigned long reused = nemo_take_pages_from_list(0);
                if (reused) return (void *)reused;
            }
            if (report && !chain) {
                _printk_sync("[ALLOC-ERROR] nemo_dynamic_alloc: request=%lu "
                             "align=%lu list0=%p free_pages=%lu "
                             "(freed=%lu reused=%lu)\n",
                             size, align,
                             nemo_page_free_list[0],
                             nemo_page_free_pages(),
                             nemo_page_freed_count, nemo_page_reused_count);
            }
            return NULL;
        }

        void *next = (void *)(offset + size);
        void *expected = current;
        if (!__atomic_compare_exchange_n(
                &dynamic_heap_ptr, &expected, next, false, __ATOMIC_ACQ_REL,
                __ATOMIC_RELAXED)) {
            continue;
        }

        nemo_heap_account(size);

        uint64_t *zero_ptr = (uint64_t *)offset;
        unsigned long zero_words = size / 8;
        for (unsigned long i = 0; i < zero_words; i++) {
            zero_ptr[i] = 0;
        }
        return (void *)offset;
    }
}

// Embedded Swift's weak swift_allocObject obtains heap storage through
// posix_memalign; left unresolved, the weak call resolves to zero and
// swift_allocObject traps. Allocation goes through the object allocator,
// which writes the header free() needs. The overflow bound includes the
// allocator's own 16-byte round-up; 22 is EINVAL and 12 ENOMEM.
int posix_memalign(void **result, size_t alignment, size_t size) {
    if (!result || alignment < sizeof(void *) ||
        (alignment & (alignment - 1)) != 0) {
        return 22;
    }

    uintptr_t max_value = ~(uintptr_t)0;
    uintptr_t padding = alignment - 1;
    if (padding > max_value - 15 || size > max_value - padding - 15) {
        *result = NULL;
        return 12;
    }

    void *allocation = nemo_lin(nemo_object_alloc_aligned(
        (unsigned long)size, (unsigned long)alignment));
    if (!allocation) {
        *result = NULL;
        return 12;
    }
    *result = allocation;
    return 0;
}

// Embedded Swift releases arrays and boxes with free() -- swift_deallocBox and
// every ContiguousArrayStorage deinit in the image tail-call it -- and nothing
// defined it. The link resolved it to address zero, so the first Swift
// deallocation would have branched there. nemo_object_free refuses anything
// it did not hand out, so a pointer from elsewhere leaks instead of
// corrupting a free list.
void free(void *ptr) {
    nemo_object_free(ptr);
}

// === NemoCPS Runtime Bridge ===
// The NemoCPSPass LLVM plugin transforms all C functions into CPS state machines
// that call slab_alloc_frame, slab_free_frame, and enqueue_task_global.
// These bridge the CPS convention to the nemoOS runtime facilities.

#define SLAB_BUCKET_GRANULE 64UL
#define SLAB_FRAME_FREE (1ULL << 63)
#define SLAB_FRAME_OVERSIZED 0xFFFFFFFFULL
// Frames are cached per core. Every CPS call allocates a frame and
// every return frees one, so the common path must write nothing another core
// reads: a global free list's CAS retried 1.7 times per allocation on four
// busy cores. Each core keeps two magazines per size class, loaded and
// previous, as in Bonwick's magazine allocator; only when both are exhausted
// is a whole magazine exchanged at the class's depot, under its lock. Pushes
// and pops mask interrupts, because interrupt chains allocate too.
#define NEMO_MAG_ROUNDS 32
struct nemo_magazine {
    struct nemo_magazine *next;             /* depot list link */
    uint32_t rounds;
    void *round[NEMO_MAG_ROUNDS];
};

struct nemo_depot {
    volatile uint32_t lock;
    struct nemo_magazine *full;
    struct nemo_magazine *empty;
} __attribute__((aligned(64)));
static struct nemo_depot nemo_depots[NUM_SLAB_BUCKETS];

static void nemo_depot_lock(struct nemo_depot *d) {
    while (__atomic_exchange_n(&d->lock, 1u, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&d->lock, __ATOMIC_RELAXED))
            __asm__ volatile("yield");
}
static void nemo_depot_unlock(struct nemo_depot *d) {
    __atomic_store_n(&d->lock, 0u, __ATOMIC_RELEASE);
}

static struct nemo_magazine *nemo_magazine_new(void) {
    struct nemo_magazine *m = nemo_dynamic_alloc(sizeof(*m));
    if (m) { m->next = NULL; m->rounds = 0; }
    return m;
}

// A full magazine for this core's loaded slot, from the depot; NULL when the
// depot has none. The empty previous magazine goes back to the depot.
static void *nemo_cache_refill(struct nemo_frame_cache *c, int bucket) {
    struct nemo_depot *d = &nemo_depots[bucket];
    struct nemo_magazine *full;
    nemo_this_core()->perf.depot++;
    nemo_depot_lock(d);
    full = d->full;
    if (full) {
        d->full = full->next;
        struct nemo_magazine *e = c->prev[bucket];
        if (e) { e->next = d->empty; d->empty = e; }
        c->prev[bucket] = c->loaded[bucket];
        c->loaded[bucket] = full;
    }
    nemo_depot_unlock(d);
    if (!full) return NULL;
    return full->round[--full->rounds];
}

// Room in this core's loaded slot for a freed frame: the full previous
// magazine goes to the depot and an empty one takes the loaded slot.
static bool nemo_cache_spill(struct nemo_frame_cache *c, int bucket) {
    struct nemo_depot *d = &nemo_depots[bucket];
    nemo_this_core()->perf.depot++;
    nemo_depot_lock(d);
    struct nemo_magazine *e = d->empty;
    if (e) d->empty = e->next;
    nemo_depot_unlock(d);
    if (!e) {
        e = nemo_magazine_new();
        if (!e) return false;
    }
    e->rounds = 0;
    nemo_depot_lock(d);
    struct nemo_magazine *p = c->prev[bucket];
    if (p) { p->next = d->full; d->full = p; }
    nemo_depot_unlock(d);
    c->prev[bucket] = c->loaded[bucket];
    c->loaded[bucket] = e;
    return true;
}

static inline int get_slab_bucket(unsigned long size) {
    if (size == 0 || size > SLAB_BUCKET_GRANULE * NUM_SLAB_BUCKETS) return -1;
    return (int)((size - 1) / SLAB_BUCKET_GRANULE);
}

static inline unsigned long get_bucket_size(int bucket) {
    return SLAB_BUCKET_GRANULE * (unsigned long)(bucket + 1);
}

// Taking a frame from, and giving one to, this core's loaded magazine without
// masking interrupts, which cost half of an allocation and free on HVF. Each
// is a restartable sequence: nothing is visible until its last store, and an
// interrupt taken before it resumes the sequence from the start
// (nemo_frame_cache_restart), on the same core. pop returns the frame or 0,
// push true or false; 0 / false means the loaded magazine is missing, empty or
// full, and the masked path exchanges it.
_Static_assert(offsetof(struct nemo_magazine, rounds) == 8, "magazine layout the fast paths assume");
_Static_assert(offsetof(struct nemo_magazine, round) == 16, "magazine layout the fast paths assume");
_Static_assert(NEMO_MAG_ROUNDS == 32, "nemo_cache_push_fast compares with 32");
void *nemo_cache_pop_fast(struct nemo_magazine **loaded);
bool nemo_cache_push_fast(struct nemo_magazine **loaded, void *frame);
extern char nemo_cache_pop_seq[], nemo_cache_pop_commit[];
extern char nemo_cache_push_seq[], nemo_cache_push_commit[];
extern char nemo_frame_alloc_seq[], nemo_frame_alloc_commit[];
extern char nemo_frame_free_seq[], nemo_frame_free_commit[];
__asm__(
    "    .text\n"
    "    .p2align 4\n"
    "    .globl nemo_cache_pop_fast\n"
    "nemo_cache_pop_fast:\n"
    "nemo_cache_pop_seq:\n"
    "    ldr     x1, [x0]\n"
    "    cbz     x1, 1f\n"
    "    ldr     w2, [x1, #8]\n"
    "    cbz     w2, 1f\n"
    "    sub     w2, w2, #1\n"
    "    add     x3, x1, #16\n"
    "    ldr     x4, [x3, w2, uxtw #3]\n"
    "    str     w2, [x1, #8]\n"
    "nemo_cache_pop_commit:\n"
    "    mov     x0, x4\n"
    "    ret\n"
    "1:  mov     x0, #0\n"
    "    ret\n"
    "    .p2align 4\n"
    "    .globl nemo_cache_push_fast\n"
    "nemo_cache_push_fast:\n"
    "nemo_cache_push_seq:\n"
    "    ldr     x2, [x0]\n"
    "    cbz     x2, 1f\n"
    "    ldr     w3, [x2, #8]\n"
    "    cmp     w3, #32\n"
    "    b.hs    1f\n"
    "    add     x4, x2, #16\n"
    "    str     x1, [x4, w3, uxtw #3]\n"
    "    add     w3, w3, #1\n"
    "    str     w3, [x2, #8]\n"
    "nemo_cache_push_commit:\n"
    "    mov     w0, #1\n"
    "    ret\n"
    "1:  mov     w0, #0\n"
    "    ret\n");

// An interrupt taken inside either sequence, before its commit, resumes it
// from the start. pt_regs: pc at 256.
static void nemo_frame_cache_restart(void *regs) {
    uint64_t *pc = (uint64_t *)((char *)regs + 256);
    if (*pc >= (uint64_t)nemo_cache_pop_seq && *pc < (uint64_t)nemo_cache_pop_commit)
        *pc = (uint64_t)nemo_cache_pop_seq;
    else if (*pc >= (uint64_t)nemo_cache_push_seq && *pc < (uint64_t)nemo_cache_push_commit)
        *pc = (uint64_t)nemo_cache_push_seq;
    else if (*pc >= (uint64_t)nemo_frame_alloc_seq && *pc < (uint64_t)nemo_frame_alloc_commit)
        *pc = (uint64_t)nemo_frame_alloc_seq;
    else if (*pc >= (uint64_t)nemo_frame_free_seq && *pc < (uint64_t)nemo_frame_free_commit)
        *pc = (uint64_t)nemo_frame_free_seq;
}

// A cached frame for this core, or NULL.
static void *nemo_cache_pop(int bucket) {
    void *fast = nemo_cache_pop_fast(
        &nemo_this_core()->frames.loaded[bucket]);
    if (fast) return fast;
    uint64_t daif;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #2" : "=r"(daif) :: "memory");
    struct nemo_frame_cache *c = &nemo_this_core()->frames;
    void *base = NULL;
    struct nemo_magazine *m = c->loaded[bucket];
    if (m && m->rounds) {
        base = m->round[--m->rounds];
    } else {
        struct nemo_magazine *p = c->prev[bucket];
        if (p && p->rounds) {
            c->prev[bucket] = m;
            c->loaded[bucket] = p;
            base = p->round[--p->rounds];
        } else {
            base = nemo_cache_refill(c, bucket);
        }
    }
    nemo_irq_restore(daif);
    return base;
}

// Keep a freed frame on this core; false only if no magazine could be had.
static bool nemo_cache_push(int bucket, void *base) {
    if (nemo_cache_push_fast(
            &nemo_this_core()->frames.loaded[bucket], base))
        return true;
    uint64_t daif;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #2" : "=r"(daif) :: "memory");
    struct nemo_frame_cache *c = &nemo_this_core()->frames;
    bool ok = true;
    struct nemo_magazine *m = c->loaded[bucket];
    if (!m || m->rounds == NEMO_MAG_ROUNDS) {
        struct nemo_magazine *p = c->prev[bucket];
        if (p && p->rounds == 0) {
            c->prev[bucket] = m;
            c->loaded[bucket] = p;
        } else {
            ok = nemo_cache_spill(c, bucket);
        }
        m = c->loaded[bucket];
    }
    if (ok) m->round[m->rounds++] = base;
    nemo_irq_restore(daif);
    return ok;
}

// The rest of allocation: sizes the fast path does not take, an empty
// magazine, and frames not yet in any cache. Entered from slab_alloc_frame. A
// cached frame whose header is not "free, this class" was written by something
// that does not own it (fail-stop). Only the header is zeroed: a
// frame's contents are written before they are read, and zeroing all of it
// cost 15% of a one-byte syscall.
void *nemo_frame_alloc_slow(unsigned long size) {
    unsigned long alloc_size = size + 16;
    int bucket = get_slab_bucket(alloc_size);
    uint64_t *hdr = NULL;

    if (bucket >= 0) {
        hdr = nemo_cache_pop(bucket);
        if (hdr) {
            if (hdr[0] != (SLAB_FRAME_FREE | (uint64_t)bucket)) {
                _printk_sync("[NEMO-FATAL] slab_alloc_frame: corrupt cached "
                             "frame %p bucket=%d metadata=%lx\n",
                             hdr, bucket, hdr[0]);
                for (;;) __asm__ volatile("wfe");
            }
            NEMO_PERF(slab_hit);
        }
        alloc_size = get_bucket_size(bucket);
    }
    if (!hdr) {
        NEMO_PERF(slab_miss);
        hdr = nemo_dynamic_alloc(alloc_size);
        if (!hdr) {
            if (!nemo_chain_alloc[get_core_id()])
                _printk_sync("[NEMO-FATAL] slab_alloc_frame: allocation failed "
                             "size=%lu bucket=%d\n", size, bucket);
            return NULL;
        }
    }
    hdr[0] = (bucket >= 0) ? (uint64_t)bucket : SLAB_FRAME_OVERSIZED;
    hdr[1] = size;
    __builtin_memset(hdr + 2, 0,
                     size < sizeof(struct TaskFrame) ? size : sizeof(struct TaskFrame));
    return hdr + 2;
}

unsigned long nemo_cps_frame_bytes(const void *handler, unsigned long floor) {
    return nemo_cps_frame_bytes_inline(handler, floor);
}

// The rest of freeing: a frame already free, one of no size class, from
// slab_free_frame. A frame for which no magazine can be had leaks.
void nemo_frame_free_slow(void *frame) {
    if (!frame) return;
    uint64_t *hdr = (uint64_t *)((char *)frame - 16);
    uint64_t metadata = hdr[0];

    if (metadata & SLAB_FRAME_FREE) {
        _printk_sync("[NEMO-FATAL] slab_free_frame: duplicate free frame=%p "
                     "metadata=%lx caller=%p handler=%p task=%p core=%u\n",
                     frame, metadata, __builtin_return_address(0),
                     (void *)((struct TaskFrame *)frame)->handler,
                     ((struct TaskFrame *)frame)->virtual_task_struct,
                     get_core_id());
        return;
    }

    int bucket = (int)metadata;
    if (bucket >= 0 && bucket < NUM_SLAB_BUCKETS) {
        hdr[0] = SLAB_FRAME_FREE | (uint64_t)bucket;
        NEMO_PERF(slab_free);
        if (!nemo_cache_push(bucket, hdr))
            hdr[0] = (uint64_t)bucket;
    }
}

// A cached frame whose header is not "free, this class" means something
// wrote to memory it does not own (fail-stop).
void nemo_frame_alloc_corrupt(uint64_t *hdr, unsigned long bucket) {
    _printk_sync("[NEMO-FATAL] slab_alloc_frame: corrupt cached frame %p "
                 "bucket=%lu metadata=%lx\n", hdr, bucket, hdr[0]);
    for (;;) __asm__ volatile("wfe");
}

// The loaded magazine is missing or full: the masked path exchanges it. A
// frame for which no magazine can be had leaks.
void nemo_frame_free_spill(uint64_t *hdr, unsigned long bucket) {
    if (!nemo_cache_push((int)bucket, hdr))
        hdr[0] = bucket;
}

// slab_alloc_frame and slab_free_frame in one sequence each, as the C versions
// were a third of a ping-pong round trip:
// size class, this core's loaded magazine, the restartable pop or push, and
// for an allocation the header checks; the rest goes to the C paths. Slab
// header {class or FREE|class, size} at -16; 48 <= size <= 64 * 128 - 16 is
// fast. A frame on its task's stack is popped, not freed, as
// its on_stack says: a direct call there does not write its task.
_Static_assert(NUM_SLAB_BUCKETS == 128 && SLAB_BUCKET_GRANULE == 64, "class arithmetic");
_Static_assert(sizeof(struct TaskFrame) == 48, "three pairs of zeros");
extern char nemo_frame_alloc_seq[], nemo_frame_alloc_commit[];
extern char nemo_frame_free_seq[], nemo_frame_free_commit[];
__asm__(
    "    .text\n"
    "    .p2align 4\n"
    "    .globl slab_alloc_frame\n"
    "slab_alloc_frame:\n"
    "    cmp     x0, #48\n"
    "    b.lo    nemo_frame_alloc_slow\n"
    "    add     x1, x0, #15\n"
    "    lsr     x1, x1, #6\n"
    "    cmp     x1, #128\n"
    "    b.hs    nemo_frame_alloc_slow\n"
    NEMO_MRS_CPU_OFFSET("x2")
    "    adrp    x3, nemo_this_core_ptr\n"
    "    add     x3, x3, :lo12:nemo_this_core_ptr\n"
    "    ldr     x3, [x3, x2]\n"
    "    add     x3, x3, #" NEMO_XSTR(NEMO_CORE_FRAMES) "\n"
    "    add     x3, x3, x1, lsl #3\n"
    "nemo_frame_alloc_seq:\n"
    "    ldr     x4, [x3]\n"
    "    cbz     x4, 9f\n"
    "    ldr     w5, [x4, #8]\n"
    "    cbz     w5, 9f\n"
    "    sub     w5, w5, #1\n"
    "    add     x6, x4, #16\n"
    "    ldr     x7, [x6, w5, uxtw #3]\n"
    "    str     w5, [x4, #8]\n"
    "nemo_frame_alloc_commit:\n"
    "    ldr     x8, [x7]\n"
    "    orr     x9, x1, #0x8000000000000000\n"
    "    cmp     x8, x9\n"
    "    b.ne    8f\n"
    "    stp     x1, x0, [x7]\n"
    "    stp     xzr, xzr, [x7, #16]\n"
    "    stp     xzr, xzr, [x7, #32]\n"
    "    stp     xzr, xzr, [x7, #48]\n"
    "    add     x0, x7, #16\n"
    "    ret\n"
    "8:  mov     x0, x7\n"
    "    b       nemo_frame_alloc_corrupt\n"
    "9:  b       nemo_frame_alloc_slow\n"
    "\n"
    "    .p2align 4\n"
    "    .globl slab_free_frame\n"
    "slab_free_frame:\n"
    "    cbz     x0, 7f\n"
    "    ldr     w1, [x0, #20]\n"
    "    cbnz    w1, 7f\n"
    "    ldr     x1, [x0, #-16]\n"
    "    tbnz    x1, #63, nemo_frame_free_slow\n"
    "    cmp     x1, #128\n"
    "    b.hs    nemo_frame_free_slow\n"
    "    sub     x7, x0, #16\n"
    "    orr     x2, x1, #0x8000000000000000\n"
    "    str     x2, [x7]\n"
    NEMO_MRS_CPU_OFFSET("x2")
    "    adrp    x3, nemo_this_core_ptr\n"
    "    add     x3, x3, :lo12:nemo_this_core_ptr\n"
    "    ldr     x3, [x3, x2]\n"
    "    add     x3, x3, #" NEMO_XSTR(NEMO_CORE_FRAMES) "\n"
    "    add     x3, x3, x1, lsl #3\n"
    "nemo_frame_free_seq:\n"
    "    ldr     x4, [x3]\n"
    "    cbz     x4, 9f\n"
    "    ldr     w5, [x4, #8]\n"
    "    cmp     w5, #32\n"
    "    b.hs    9f\n"
    "    add     x6, x4, #16\n"
    "    str     x7, [x6, w5, uxtw #3]\n"
    "    add     w5, w5, #1\n"
    "    str     w5, [x4, #8]\n"
    "nemo_frame_free_commit:\n"
    "7:  ret\n"
    "9:  mov     x0, x7\n"
    "    b       nemo_frame_free_spill\n");

// A task's chain leaving this core -- it blocks, yields, goes back to EL0
// through the queue, or retries -- stops running here. If Linux treats its
// FP/SIMD state as live in this CPU (TIF_FOREIGN_FPSTATE clear: see the EL0
// vectors), that state is saved to the task first, as fpsimd_thread_switch
// does at a switch, and the flag set: wherever the task runs next reads the
// memory copy. Only the task this core runs can have its state here.
static void nemo_leave_cpu(const struct TaskFrame *frame) {
    if (!frame) return;
    unsigned int core = get_core_id();
    void *task = frame->virtual_task_struct;
    if (task && nemo_core_of(core)->ctx.current == task) {
        unsigned long *ti = (unsigned long *)((char *)task + NEMO_TASK_TI_FLAGS_OFFSET);
        if (!(__atomic_load_n(ti, __ATOMIC_RELAXED) &
              (1UL << NEMO_TIF_FOREIGN_FPSTATE))) {
            extern void nemo_fpsimd_save_live(void *state);
            nemo_fpsimd_save_live((char *)task + NEMO_TASK_FPSIMD_OFFSET);
            __atomic_fetch_or(ti, 1UL << NEMO_TIF_FOREIGN_FPSTATE,
                              __ATOMIC_RELAXED);
        }
        nemo_set_current(core, nemo_core_idle(core));
    }
}

void enqueue_task_global(void *frame) {
    nemo_leave_cpu(frame);
    nemo_runnable(frame);
}

//===----------------------------------------------------------------------===//
// Where a task may run: only on a core in its cpus_ptr, as per-CPU
// kthreads check and per-CPU data needs. Each core has an inbox any core may
// push to and only its owner takes from; a frame the event loop would run on a
// core its task may not use goes to one it may. A chain between scheduling
// points stays on its core, as Linux code between preemption points does.
//===----------------------------------------------------------------------===//

// Whether this core's event loop has a frame waiting ahead of everything else:
// the switched-to task, or its inbox.
static inline bool nemo_inbox_pending(unsigned int core) {
    return nemo_core_of(core)->inbox.ready ||
           __atomic_load_n(&nemo_core_of(core)->inbox.enq, __ATOMIC_RELAXED) !=
               __atomic_load_n(&nemo_core_of(core)->inbox.deq, __ATOMIC_RELAXED);
}

static void nemo_inbox_push(unsigned int core, void *frame);
// The task a blocking switch-out switched this core to (nemo_switch_take_
// next) goes to this core's switch slot, which the event loop runs first;
// the run queue already has it as curr, so its dispatch starts no switch-in.
// It is not dispatched from here: __schedule may be running inside a trap,
// and a chain started there would return to EL0 on that trap's stack.
static void nemo_switch_run_next(struct TaskFrame *unused) {
    (void)unused;
    unsigned int core = get_core_id();
    struct TaskFrame *next = nemo_core_of(core)->ctx.switch_next;
    if (!next) return;
    nemo_core_of(core)->ctx.switch_next = NULL;
    if (nemo_core_of(core)->inbox.ready) {
        nemo_inbox_push(core, next);
        return;
    }
    nemo_core_of(core)->inbox.ready = next;
}
unsigned long nemo_affinity_forwarded;


//===----------------------------------------------------------------------===//
// Run queues. A runnable task is a frame here and nowhere
// else. Each core orders its own: real-time tasks first, by priority, then the
// rest by se.vruntime plus a per-task offset, as a binary heap under a
// per-core lock with interrupts masked. An idle core takes the lowest from
// another core's heap when that task may run on it.
//===----------------------------------------------------------------------===//

// A blocking task keeps its lag, as update_entity_lag and place_entity keep it
// (nemo_note_block), and wakes at its new core's average less that lag
// (nemo_placed_key); a new task starts at the average. The offset makes keys
// comparable, since no cfs_rq sets a new task's vruntime. It is
// in thread.cpu_context.x22 (zeroed by copy_thread), a blocked task's lag in
// x23, and in x24 0 new, 1 blocked, 2 placed and not blocked since. The floor
// only rises: it is the key of the last task taken.
static void nemo_runq_note_top(struct nemo_runq *q);
static uint32_t nemo_runq_len(unsigned int core) {
    return __atomic_load_n(&nemo_core_of(core)->runq.n, __ATOMIC_ACQUIRE);
}
// The cores whose queues hold a real-time task, as rq->rd->rto_mask marks
// the CPUs a real-time task waits on (rt_set_overload).
static struct nemo_cpumask nemo_rt_overload;
#define NEMO_MAX_PRIO (NEMO_MAX_RT_PRIO + 40)
extern unsigned int sysctl_sched_base_slice;
unsigned long nemo_runq_stolen;
unsigned long nemo_runq_balanced;
unsigned long nemo_runq_wait_max;          /* cntvct ticks, the longest wait */
static unsigned long nemo_runq_starved_reports;

static inline uint64_t nemo_runq_now(void) {
    uint64_t t;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
    return t;
}

// A runnable task that waits two seconds for its turn is starving: report it
// (a few times), since whatever it would have done is not being done. The report
// says what the core was doing meanwhile -- how many entries it queued and what
// it ran, for how long -- which is what tells a burst of a thousand tasks from
// a core that stopped. Another core's counter can read a little ahead of this
// one's under a hypervisor, so a negative wait is no wait.
// The group level a task was just taken from, for the report of a long wait: its
// own floor and size and its node's key, set by nemo_group_take under the queue's lock.
static uint64_t nemo_note_level_floor, nemo_note_node_key;
static uint32_t nemo_note_level_n;
static void nemo_runq_note_wait(unsigned int core, const struct nemo_runq_ent *e) {
    int64_t d = (int64_t)(nemo_runq_now() - e->since);
    uint64_t f = nemo_cnt_freq(), w = d > 0 ? (uint64_t)d : 0;
    if (w > nemo_runq_wait_max) nemo_runq_wait_max = w;
    if (w < 2 * f || nemo_runq_starved_reports >= 8) return;
    nemo_runq_starved_reports++;
    void *t = ((struct TaskFrame *)e->frame)->virtual_task_struct;
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    void *cur = p->task;
    uint64_t at = __atomic_load_n(&p->at, __ATOMIC_ACQUIRE);
    _printk_sync("[NEMO-ANOM] run queue %u: task %.16s pid %d waited %lu ms (rank %u key %lx floor %lx); "
                 "the core queued %u and ran %.16s pid %d prio %ld for %lu ms; task grouped %d (level floor %lx, level n %u, node key %lx)\n",
                 core, t ? (const char *)t + NEMO_TASK_COMM_OFFSET : "-",
                 t ? *(const int32_t *)((const char *)t + NEMO_TASK_PID_OFFSET) : -1,
                 (unsigned long)(w / (f / 1000)), e->rank, (unsigned long)e->key,
                 (unsigned long)nemo_core_of(core)->runq.floor,
                 nemo_core_of(core)->runq.n,
                 cur && at ? (const char *)cur + NEMO_TASK_COMM_OFFSET : "idle",
                 cur && at ? *(const int32_t *)((const char *)cur + NEMO_TASK_PID_OFFSET) : -1,
                 (long)p->prio, at ? (unsigned long)(nemo_ns_since(at, nemo_runq_now()) / 1000000u) : 0ul,
                 t ? (int)nemo_task_grouped(t) : -1, (unsigned long)nemo_note_level_floor, nemo_note_level_n,
                 (unsigned long)nemo_note_node_key);
    {
        struct nemo_core *tk = nemo_core_of(get_core_id());
        _printk_sync("[NEMO-ANOM]   taken by core %u; its last idle period lasted %lu ms and ended %lu ms ago\n",
                     get_core_id(), (unsigned long)(nemo_ticks_ns(tk->idle_last_ticks) / 1000000u),
                     (unsigned long)(nemo_ns_since(tk->idle_ended, nemo_runq_now()) / 1000000u));
    }
    for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c) {
        struct nemo_core *k = nemo_core_of(c);
        if (!k) continue;
        void *kt = k->pick.task;
        uint64_t kat = __atomic_load_n(&k->pick.at, __ATOMIC_ACQUIRE);
        uint64_t is = __atomic_load_n(&k->idle_since, __ATOMIC_RELAXED);
        _printk_sync("[NEMO-ANOM]   core %u: root weight %lu load avg %lu; rt %u, first rank %u key %lx; queued %u, idling %u, in the idle loop %lu ms, %s pid %d for %lu ms\n",
                     c, (unsigned long)k->runq.sum_w, (unsigned long)k->runq.load_avg, k->runq.rt_n, k->runq.n ? k->runq.heap[0].rank : 9u,
                     k->runq.n ? (unsigned long)k->runq.heap[0].key : 0ul, k->runq.n, k->ctx.idling,
                     is ? (unsigned long)(nemo_ns_since(is, nemo_runq_now()) / 1000000u) : 0ul,
                     kt && kat ? (const char *)kt + NEMO_TASK_COMM_OFFSET : "idle",
                     kt && kat ? *(const int32_t *)((const char *)kt + NEMO_TASK_PID_OFFSET) : -1,
                     kat ? (unsigned long)(nemo_ns_since(kat, nemo_runq_now()) / 1000000u) : 0ul);
    }
}

// Whether a is to run before b: by rank, then by key (vruntime differences
// compared signed, as Linux compares them); real-time tasks of one priority
// in their order in the queue (dkey: nemo_runq_entry). A heap keeps no order
// among equal keys, and without it a task of one priority could wait while
// others of it came and went (LTP sched_football: crazy fans queued for
// seconds behind fans woken after them).
static inline bool nemo_runq_before(const struct nemo_runq_ent *a,
                                    const struct nemo_runq_ent *b) {
    if (a->rank != b->rank) return a->rank < b->rank;
    if (a->rank == 0 && a->key == b->key) return (int64_t)(a->dkey - b->dkey) < 0;
    return (int64_t)(a->key - b->key) < 0;
}

// A level's heap: insert, take out at a position, and put back in order an
// entry whose key changed. The root queue of a core is one level; a group's
// node on that core is another.
static void nemo_heap_insert(struct nemo_runq_ent *h, uint32_t *n,
                             struct nemo_runq_ent e) {
    uint32_t i = (*n)++;
    while (i > 0) {
        uint32_t up = (i - 1) / 2;
        if (!nemo_runq_before(&e, &h[up])) break;
        h[i] = h[up];
        i = up;
    }
    h[i] = e;
}
static void nemo_heap_place(struct nemo_runq_ent *h, uint32_t n, uint32_t i,
                            struct nemo_runq_ent e) {
    while (i && nemo_runq_before(&e, &h[(i - 1) / 2])) {
        h[i] = h[(i - 1) / 2];
        i = (i - 1) / 2;
    }
    for (;;) {
        uint32_t c = 2 * i + 1;
        if (c >= n) break;
        if (c + 1 < n && nemo_runq_before(&h[c + 1], &h[c])) c++;
        if (!nemo_runq_before(&h[c], &e)) break;
        h[i] = h[c];
        i = c;
    }
    h[i] = e;
}
static struct nemo_runq_ent nemo_heap_remove(struct nemo_runq_ent *h, uint32_t *n,
                                             uint32_t at) {
    struct nemo_runq_ent top = h[at];
    struct nemo_runq_ent last = h[--(*n)];
    if (at < *n) nemo_heap_place(h, *n, at, last);
    return top;
}

static inline uint64_t nemo_runq_lock(struct nemo_runq *q) {
    uint64_t daif = nemo_irq_save();
    while (__atomic_exchange_n(&q->lock, 1u, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&q->lock, __ATOMIC_RELAXED)) __asm__ volatile("yield");
    return daif;
}
static inline void nemo_runq_unlock(struct nemo_runq *q, uint64_t daif) {
    __atomic_store_n(&q->lock, 0u, __ATOMIC_RELEASE);
    nemo_irq_restore(daif);
}

static inline uint64_t *nemo_task_vkey_offset(void *t) {
    return (uint64_t *)((char *)t + NEMO_TASK_CPU_CONTEXT_OFFSET +
                        NEMO_CPU_CONTEXT_X22_OFFSET);
}
static inline int64_t *nemo_task_vlag(void *t) {
    return (int64_t *)((char *)t + NEMO_TASK_CPU_CONTEXT_OFFSET +
                       NEMO_CPU_CONTEXT_X23_OFFSET);
}
static inline uint64_t *nemo_task_vlag_state(void *t) {
    return (uint64_t *)((char *)t + NEMO_TASK_CPU_CONTEXT_OFFSET +
                        NEMO_CPU_CONTEXT_X24_OFFSET);
}
static inline uint64_t nemo_task_vkey(void *t) {
    return *(volatile uint64_t *)((char *)t + NEMO_TASK_SE_VRUNTIME_OFFSET) +
           *nemo_task_vkey_offset(t);
}
#define NEMO_NICE_0_LOAD (1UL << 20)
static inline uint64_t nemo_task_weight(void *t) {
    uint64_t w = *(volatile unsigned long *)((char *)t + NEMO_TASK_SE_WEIGHT_OFFSET);
    return w ? w : NEMO_NICE_0_LOAD;
}
// A base slice in virtual time at the task's weight: a woken task's
// deadline is its key plus this, as place_entity sets it.
static inline uint64_t nemo_task_vslice(void *t) {
    return (uint64_t)sysctl_sched_base_slice * NEMO_NICE_0_LOAD / nemo_task_weight(t);
}

static uint64_t nemo_cnt_freq(void);

// avg_vruntime of a core's run queue: the weighted average of its queued
// fair keys and, when `with_curr`, the key its running fair task has reached
// (from its pick line), rounded down as avg_vruntime rounds. The weight it is
// over, scale_load_down's units, in *load. Read without the queue's lock, as a
// waker reads it.
static uint64_t nemo_runq_avg(unsigned int core, bool with_curr, uint64_t *load) {
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    uint64_t floor = __atomic_load_n(&q->floor, __ATOMIC_RELAXED);
    int64_t sum_wk = q->sum_wk, sum_w = (int64_t)q->sum_w;
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    uint64_t at = with_curr ? __atomic_load_n(&p->at, __ATOMIC_ACQUIRE) : 0;
    if (at && p->fair) {
        uint64_t ran_ns = nemo_ns_since(at, nemo_runq_now());
        uint64_t key = p->vkey + nemo_pick_vns(p, ran_ns);
        int64_t w = (int64_t)(p->weight >> 10);
        sum_wk += w * (int64_t)(key - floor);
        sum_w += w;
    }
    *load = sum_w > 0 ? (uint64_t)sum_w : 0;
    if (sum_w <= 0) return floor;
    if (sum_wk < 0) sum_wk -= sum_w - 1;
    return floor + (uint64_t)(sum_wk / sum_w);
}

// update_entity_lag's bound: a slice and a tick in the task's virtual time.
static inline int64_t nemo_lag_bound(void *t, int64_t lag) {
    int64_t lim = (int64_t)(((uint64_t)sysctl_sched_base_slice + NEMO_TICK_NSEC) *
                            NEMO_NICE_0_LOAD / nemo_task_weight(t));
    return lag < -lim ? -lim : lag > lim ? lim : lag;
}

// update_entity_lag, at a block: the core's average with the blocking task
// counted -- it is the curr -- less its key, bounded.
static void nemo_note_block(unsigned int core, void *t) {
    uint64_t load, key = nemo_task_vkey(t), w = nemo_task_weight(t);
    uint64_t v = nemo_runq_avg(core, false, &load);
    int64_t lw = (int64_t)(w >> 10);
    v += (uint64_t)((int64_t)(key - v) * lw / ((int64_t)load + lw));
    *nemo_task_vlag(t) = nemo_lag_bound(t, (int64_t)(v - key));
    *nemo_task_vlag_state(t) = NEMO_VLAG_BLOCKED;
}

// update_entity_lag for a fair task leaving `core` without blocking, as
// migrate_task_rq_fair's dequeue takes it: against the core's average with
// its running task and this one counted once (`queued`: in the queue's
// sums; else added, in place of the pick line if it is the curr), bounded.
// Keys of different cores are not one scale: carried across unbounded, a
// key stolen from a core whose floor lagged its curr arrived seconds ahead
// of the new core's tasks, or behind them, and starved them.
static int64_t nemo_moving_lag(unsigned int core, void *t, bool queued) {
    uint64_t load, key = nemo_task_vkey(t);
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    bool running = __atomic_load_n(&p->at, __ATOMIC_ACQUIRE) && p->task == t;
    uint64_t v = nemo_runq_avg(core, !running, &load);
    if (!queued) {
        int64_t lw = (int64_t)(nemo_task_weight(t) >> 10);
        v += (uint64_t)((int64_t)(key - v) * lw / ((int64_t)load + lw));
    }
    return nemo_lag_bound(t, (int64_t)(v - key));
}

// place_entity: `core`'s average less the lag, the lag inflated by
// (W + w) / W so that it is the lag once the task is counted in W.
static uint64_t nemo_key_at_lag(void *t, unsigned int core, int64_t lag) {
    uint64_t load, v = nemo_runq_avg(core, true, &load);
    if (lag && load)
        lag = lag * ((int64_t)load + (int64_t)(nemo_task_weight(t) >> 10)) / (int64_t)load;
    return v - (uint64_t)lag;
}

// The key a woken or new task takes on `core`: placed at its lag. A task
// that did not block keeps its key on the core it was on, as a queued
// entity keeps its vruntime, and takes its lag there to another.
static uint64_t nemo_placed_key(void *t, unsigned int core) {
    uint64_t state = *nemo_task_vlag_state(t);
    int64_t lag = 0;
    if (state == NEMO_VLAG_PLACED) {
        unsigned int last = *(const uint32_t *)((char *)t + NEMO_TASK_TI_CPU_OFFSET);
        if (last >= NEMO_NR_CPUS || last == core) return nemo_task_vkey(t);
        lag = nemo_moving_lag(last, t, false);
    } else if (state == NEMO_VLAG_BLOCKED) {
        lag = *nemo_task_vlag(t);
    }
    return nemo_key_at_lag(t, core, lag);
}
static inline uint64_t nemo_task_dkey(void *t, uint64_t key) {
    return key + (*(volatile uint64_t *)((char *)t + NEMO_TASK_SE_DEADLINE_OFFSET) -
                  *(volatile uint64_t *)((char *)t + NEMO_TASK_SE_VRUNTIME_OFFSET));
}

// The order a task's frame takes: rank 0 and its priority for a real-time
// task, rank 1 and its key otherwise, placed if it is joining (woken or new),
// its key then set by nemo_runnable (place_entity). A frame of no task (the
// boot chain) sorts as a fair task at the floor.
static struct nemo_runq_ent nemo_runq_entry(struct nemo_runq *q, void *frame,
                                            bool placed, bool head) {
    struct nemo_runq_ent e = { .rank = 1u, .key = q->floor, .frame = frame };
    void *t = ((struct TaskFrame *)frame)->virtual_task_struct;
    if (!t) return e;
    int32_t prio = *(volatile int32_t *)((char *)t + NEMO_TASK_PRIO_OFFSET);
    if (prio < NEMO_MAX_RT_PRIO) {
        e.rank = 0;
        e.key = (uint64_t)prio;
        e.dkey = (uint64_t)(head ? --q->rt_head : ++q->rt_tail);
        return e;
    }
    e.key = nemo_task_vkey(t);
    e.w = (uint32_t)(*(volatile unsigned long *)((char *)t + NEMO_TASK_SE_WEIGHT_OFFSET) >> 10);
    if (placed)
        e.dkey = e.key + nemo_task_vslice(t);
    else
        e.dkey = nemo_task_dkey(t, e.key);
    return e;
}


//===----------------------------------------------------------------------===//
// CPU cgroups as the event loop's own queue tree. On each
// core a group with runnable work there has a node: a level of its own, as the
// root queue is, and an entry in its parent's level, as a group sched_entity
// has in its parent cfs_rq. The loop takes the first entry of the root level
// and descends through nodes to a task; the root group is the core's queue.
//===----------------------------------------------------------------------===//

// Nodes live under the core's queue lock. An emptied node keeps its key, as a
// group entity keeps its vruntime, bounded to a slice of the level's average on
// return; one empty for a second is freed. A node's weight is its group's share
// here (calc_group_shares) from the weights themselves, not PELT, kept in a
// nemo_gshare; it is reweighted as update_cfs_group is called, its lag scaled
// as reweight_entity scales vlag. A node's entry has the frame's low bit set.
extern char root_task_group[];
#define NEMO_GNODE_TAG  1UL
// A group's runnable weight on all cores. One per task_group address, for as
// long as some core has a node of it; found under nemo_gshare_lock, `total`
// changed with atomics by each core under its own queue lock.
struct nemo_gshare {
    struct nemo_gshare *next;
    void *tg;
    uint32_t refs;
    int64_t total;
};
static struct nemo_gshare *nemo_gshares[NEMO_GNODE_HASH];
static uint32_t nemo_gshare_lock;
struct nemo_gnode {
    struct nemo_gnode *hnext;      /* this core's hash chain */
    void *tg;                      /* its task_group: identity, read only */
    struct nemo_gnode *up;         /* its parent group's node; NULL: root */
    struct nemo_runq_ent *heap;
    uint32_t n, cap;
    uint64_t floor;
    int64_t sum_wk;
    uint64_t sum_w;
    uint64_t key;                  /* its entry's key in the parent level */
    uint32_t w;                    /* its weight there, scale_load_down */
    uint32_t queued;               /* its entry is in the parent level */
    uint64_t last;                 /* counter ticks: last queued or charged */
    struct nemo_gshare *sh;        /* the group's weight on all cores */
    uint64_t load;                 /* this node's part of sh->total */
    uint32_t run;                  /* weight of the entity running under it */
    struct nemo_gnode *runc;       /* that entity when it is a child node */
    uint32_t kids;                 /* nodes naming it as their parent */
    uint32_t orphan;               /* its cgroup is gone: on the orphan list */
};

static inline bool nemo_ent_is_group(const struct nemo_runq_ent *e) {
    return ((uintptr_t)e->frame & NEMO_GNODE_TAG) != 0;
}
static inline struct nemo_gnode *nemo_ent_group(const struct nemo_runq_ent *e) {
    return (struct nemo_gnode *)((uintptr_t)e->frame & ~NEMO_GNODE_TAG);
}
static inline void *nemo_task_tg(void *t) {
    return *(void *volatile *)((char *)t + NEMO_TASK_TASK_GROUP_OFFSET);
}
static inline bool nemo_tg_is_root(void *tg) {
    return !tg || tg == (void *)root_task_group;
}
// A queued task's group and its ancestors are alive: the task pins its css,
// and each group its parent.
static inline void *nemo_tg_parent(void *tg) {
    return *(void *volatile *)((char *)tg + NEMO_TG_PARENT_OFFSET);
}
// tg->shares at scale_load_down, at least MIN_SHARES.
static inline uint32_t nemo_tg_weight(void *tg) {
    unsigned long shares = *(volatile unsigned long *)((char *)tg + NEMO_TG_SHARES_OFFSET);
    uint32_t w = (uint32_t)(shares >> 10);
    return w ? w : 2u;
}
// A fair task outside the root group: queued in the tree.
static inline bool nemo_task_grouped(void *t) {
    return t && *(volatile int32_t *)((char *)t + NEMO_TASK_PRIO_OFFSET) >= NEMO_MAX_RT_PRIO &&
           !nemo_tg_is_root(nemo_task_tg(t));
}

// A level: the root queue's fields, or a node's.
struct nemo_lv {
    struct nemo_runq_ent *heap;
    uint32_t *n;
    uint64_t *floor;
    int64_t *sum_wk;
    uint64_t *sum_w;
};
static struct nemo_lv nemo_lv_root(struct nemo_runq *q) {
    return (struct nemo_lv){ q->heap, (uint32_t *)&q->n, &q->floor,
                             (int64_t *)&q->sum_wk, (uint64_t *)&q->sum_w };
}
static struct nemo_lv nemo_lv_node(struct nemo_gnode *g) {
    return (struct nemo_lv){ g->heap, &g->n, &g->floor, &g->sum_wk, &g->sum_w };
}
static struct nemo_lv nemo_lv_parent(struct nemo_runq *q, struct nemo_gnode *g) {
    return g->up ? nemo_lv_node(g->up) : nemo_lv_root(q);
}
static void nemo_lv_add(struct nemo_lv lv, struct nemo_runq_ent e) {
    nemo_heap_insert(lv.heap, lv.n, e);
    if (e.w) {
        *lv.sum_wk += (int64_t)e.w * (int64_t)(e.key - *lv.floor);
        *lv.sum_w += e.w;
    }
}
// Out at a position; the floor raised to its key, as the root's take does.
static struct nemo_runq_ent nemo_lv_take(struct nemo_lv lv, uint32_t at) {
    struct nemo_runq_ent e = nemo_heap_remove(lv.heap, lv.n, at);
    if (e.w) {
        *lv.sum_wk -= (int64_t)e.w * (int64_t)(e.key - *lv.floor);
        *lv.sum_w -= e.w;
    }
    if (e.rank == 1 && (int64_t)(e.key - *lv.floor) > 0) {
        *lv.sum_wk -= (int64_t)*lv.sum_w * (int64_t)(e.key - *lv.floor);
        *lv.floor = e.key;
    }
    return e;
}
static uint64_t nemo_lv_avg(struct nemo_lv lv) {
    int64_t sum_wk = *lv.sum_wk, sum_w = (int64_t)*lv.sum_w;
    if (sum_w <= 0) return *lv.floor;
    if (sum_wk < 0) sum_wk -= sum_w - 1;
    return *lv.floor + (uint64_t)(sum_wk / sum_w);
}
// The entity running under level `lvl` on this core, counted in the level's
// sums as avg_vruntime counts curr: a task (`cn` NULL), or the node `cn` of the
// group it runs in, its key moved on by the `ran_ns` it has run since its pick.
// A queued node is already in the sums at its old key; a task or an unqueued
// node is added. Out: its key, deadline and weight. A task's vruntime is
// accounted only when it leaves the core, so a task under a group level is
// moved on by `ran_ns` here too, or it stands at its pick and a woken task is
// never ahead of it.
static void nemo_lv_add_curr(const struct nemo_pick *p, void *cur, struct nemo_gnode *lvl,
                             struct nemo_gnode *cn, uint64_t ran_ns, uint64_t floor,
                             int64_t *sum_wk, int64_t *sum_w, uint64_t *ck, uint64_t *cdk,
                             uint32_t *cw) {
    if (cn) {
        *cw = cn->w;
        *ck = cn->key + ran_ns * 1024u / *cw;
        *cdk = *ck + (uint64_t)sysctl_sched_base_slice * 1024u / *cw;
        if (cn->queued) *sum_wk += (int64_t)*cw * (int64_t)(*ck - cn->key);
        else *sum_wk += (int64_t)*cw * (int64_t)(*ck - floor), *sum_w += *cw;
    } else {
        *cw = (uint32_t)(nemo_task_weight(cur) >> 10);
        uint64_t pick_key = nemo_task_vkey(cur);
        *ck = lvl ? pick_key + ran_ns * 1024u / *cw : p->vkey + nemo_pick_vns(p, ran_ns);
        *cdk = lvl ? nemo_task_dkey(cur, pick_key) : p->dkey;
        if ((int64_t)(*ck - *cdk) >= 0)
            *cdk = *ck + (uint64_t)sysctl_sched_base_slice * 1024u / *cw;
        *sum_wk += (int64_t)*cw * (int64_t)(*ck - floor);
        *sum_w += *cw;
    }
}

// Under the lock: the average of level `lvl` (the root's when NULL) with the
// entity running under it counted, as place_entity places against avg_vruntime
// with curr in it. Without curr a level whose floor a steal had raised past
// the key of the task running on it placed a new task above that task, which
// then kept the core, yielding, until its key caught up: seconds.
static uint64_t nemo_lv_avg_curr(struct nemo_runq *q, unsigned int core, struct nemo_gnode *lvl) {
    struct nemo_lv lv = lvl ? nemo_lv_node(lvl) : nemo_lv_root(q);
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    uint64_t at = __atomic_load_n(&p->at, __ATOMIC_ACQUIRE);
    void *cur = p->task;
    struct nemo_gnode *cn = NULL;
    if (!at || !p->fair || !cur) return nemo_lv_avg(lv);
    if (lvl) {
        if (!lvl->run) return nemo_lv_avg(lv);
        cn = lvl->runc;
        if (!cn && lvl != p->leaf) return nemo_lv_avg(lv);
    } else if (p->grouped) {
        if (!p->leaf) return nemo_lv_avg(lv);
        for (cn = p->leaf; cn->up; cn = cn->up) {}
    }
    int64_t sum_wk = *lv.sum_wk, sum_w = (int64_t)*lv.sum_w;
    uint64_t ck, cdk;
    uint32_t cw;
    nemo_lv_add_curr(p, cur, lvl, cn, nemo_ns_since(at, nemo_runq_now()), *lv.floor,
                     &sum_wk, &sum_w, &ck, &cdk, &cw);
    if (sum_w <= 0) return *lv.floor;
    if (sum_wk < 0) sum_wk -= sum_w - 1;
    return *lv.floor + (uint64_t)(sum_wk / sum_w);
}
static uint32_t nemo_lv_find(struct nemo_lv lv, struct nemo_gnode *g) {
    void *tagged = (void *)((uintptr_t)g | NEMO_GNODE_TAG);
    for (uint32_t i = 0; i < *lv.n; ++i)
        if (lv.heap[i].frame == tagged) return i;
    return UINT32_MAX;
}

// A block from slab_alloc_frame that is not a TaskFrame, given back:
// slab_free_frame reads a frame's on_stack (+20) to tell one on its task's
// stack, so that word is cleared first. In a group's node it is
// the upper half of its parent pointer, and every node with a parent was
// kept as if on a stack: LTP's cgroup churn ran the allocator dry.
static void nemo_slab_free_block(void *p) {
    ((uint32_t *)p)[5] = 0;
    slab_free_frame(p);
}

// Interrupts are masked: every caller holds a run queue lock.
static struct nemo_gshare *nemo_gshare_get(void *tg) {
    while (__atomic_exchange_n(&nemo_gshare_lock, 1u, __ATOMIC_ACQUIRE)) {}
    struct nemo_gshare **pp = &nemo_gshares[((uintptr_t)tg >> 6) % NEMO_GNODE_HASH];
    struct nemo_gshare *sh = *pp;
    while (sh && sh->tg != tg) sh = sh->next;
    if (!sh) {
        sh = slab_alloc_frame(sizeof(*sh));
        if (!sh) {
            _printk_sync("[NEMO-FATAL] no memory for a group's shares\n");
            for (;;) __asm__ volatile("wfe");
        }
        __builtin_memset(sh, 0, sizeof(*sh));
        sh->tg = tg;
        sh->next = *pp;
        *pp = sh;
    }
    sh->refs++;
    __atomic_store_n(&nemo_gshare_lock, 0u, __ATOMIC_RELEASE);
    return sh;
}
static void nemo_gshare_put(struct nemo_gshare *sh) {
    while (__atomic_exchange_n(&nemo_gshare_lock, 1u, __ATOMIC_ACQUIRE)) {}
    if (--sh->refs == 0) {
        struct nemo_gshare **pp = &nemo_gshares[((uintptr_t)sh->tg >> 6) % NEMO_GNODE_HASH];
        while (*pp && *pp != sh) pp = &(*pp)->next;
        if (*pp) *pp = sh->next;
        nemo_slab_free_block(sh);
    }
    __atomic_store_n(&nemo_gshare_lock, 0u, __ATOMIC_RELEASE);
}

static struct nemo_gnode *nemo_gnode_find(unsigned int core, void *tg) {
    struct nemo_gnode *g = nemo_core_of(core)->gnodes[((uintptr_t)tg >> 6) % NEMO_GNODE_HASH];
    while (g && g->tg != tg) g = g->hnext;
    return g;
}
static void nemo_gnode_free(unsigned int core, struct nemo_gnode *g);
// A node with nothing queued, running or below it, out of the tree for a
// second (or an orphan, at once): freed, and its parent looked at again --
// their cgroups may be gone, and their addresses reused.
static bool nemo_gnode_idle(struct nemo_gnode *g, uint64_t now) {
    return !g->n && !g->queued && !g->run && !g->kids &&
           (g->orphan || now - g->last >= nemo_cnt_freq());
}
static void nemo_gnode_release(unsigned int core, struct nemo_gnode *g, uint64_t now) {
    while (g && nemo_gnode_idle(g, now)) {
        struct nemo_gnode *up = g->up;
        nemo_gnode_free(core, g);
        if (up) --up->kids;
        g = up;
    }
}
// Frees idle nodes. A release frees parents too, and one may be the next in a
// hash chain, so that chain is started again after one.
static void nemo_gnode_sweep(unsigned int core) {
    uint64_t now = nemo_runq_now();
    for (struct nemo_gnode *g = nemo_core_of(core)->gorphans, *next; g; g = next) {
        next = g->hnext;
        if (nemo_gnode_idle(g, now)) {
            nemo_gnode_release(core, g, now);
            next = nemo_core_of(core)->gorphans;
        }
    }
    for (unsigned int h = 0; h < NEMO_GNODE_HASH; ++h)
        for (struct nemo_gnode *g = nemo_core_of(core)->gnodes[h], *next; g; g = next) {
            next = g->hnext;
            if (nemo_gnode_idle(g, now)) {
                nemo_gnode_release(core, g, now);
                next = nemo_core_of(core)->gnodes[h];
            }
        }
}

// A node found under another parent than its cgroup's: a dead cgroup's,
// whose address a new one reuses (a cgroup's parent never changes). It may
// still hold tasks moved out of its cgroup and nodes below it, so it stays in
// the tree as an orphan -- out of the hash and of its group's shares, its
// weight as it was -- and the new cgroup gets a node of its own.
static void nemo_gnode_orphan(unsigned int core, struct nemo_gnode *g) {
    struct nemo_gnode **pp = &nemo_core_of(core)->gnodes[((uintptr_t)g->tg >> 6) % NEMO_GNODE_HASH];
    while (*pp && *pp != g) pp = &(*pp)->hnext;
    if (*pp) *pp = g->hnext;
    g->hnext = nemo_core_of(core)->gorphans;
    nemo_core_of(core)->gorphans = g;
    g->orphan = 1;
    __atomic_fetch_sub(&g->sh->total, (int64_t)g->load, __ATOMIC_RELAXED);
    nemo_gshare_put(g->sh);
    g->sh = NULL;
    g->load = 0;
}

// The node of `tg` on `core`, made with its ancestors' if it has none.
// Without recursion: a hierarchy may be hundreds deep (LTP
// cgroup_fj_stress, 200 levels), and a frame for each level overran the
// stack. Each pass fixes the topmost level that has no node, or one under
// another parent; the path is right once a pass finds none.
static struct nemo_gnode *nemo_gnode_lookup(struct nemo_runq *q, unsigned int core, void *tg) {
    for (;;) {
        void *bad = NULL;
        struct nemo_gnode *bad_up = NULL, *leaf = NULL;
        for (void *x = tg; !nemo_tg_is_root(x); x = nemo_tg_parent(x)) {
            struct nemo_gnode *g = nemo_gnode_find(core, x);
            if (x == tg) leaf = g;
            void *p = nemo_tg_parent(x);
            struct nemo_gnode *up = nemo_tg_is_root(p) ? NULL : nemo_gnode_find(core, p);
            bool parent_ok = nemo_tg_is_root(p) || up;
            if (!g || g->up != up) {
                if (parent_ok) { bad = x; bad_up = up; }
                else bad = NULL;
            }
        }
        if (!bad) return leaf;
        struct nemo_gnode *old = nemo_gnode_find(core, bad);
        if (old) nemo_gnode_orphan(core, old);
        struct nemo_gnode *g = slab_alloc_frame(sizeof(*g));
        struct nemo_runq_ent *heap = g ? slab_alloc_frame(32 * sizeof(*heap)) : NULL;
        if (!g || !heap) {
            _printk_sync("[NEMO-FATAL] no memory for a group's run queue node\n");
            for (;;) __asm__ volatile("wfe");
        }
        __builtin_memset(g, 0, sizeof(*g));
        g->tg = bad;
        g->up = bad_up;
        if (bad_up) ++bad_up->kids;
        g->heap = heap;
        g->cap = 32;
        g->w = nemo_tg_weight(bad);
        g->sh = nemo_gshare_get(bad);
        g->floor = nemo_lv_avg(nemo_lv_parent(q, g));
        g->key = g->floor;
        g->last = nemo_runq_now();
        unsigned int h = ((uintptr_t)bad >> 6) % NEMO_GNODE_HASH;
        g->hnext = nemo_core_of(core)->gnodes[h];
        nemo_core_of(core)->gnodes[h] = g;
    }
}
// Sweeping first, at most once a second: a sweep between finding a node's
// parent and linking the node below it could free that parent.
static struct nemo_gnode *nemo_gnode_get(struct nemo_runq *q, unsigned int core, void *tg) {
    uint64_t now = nemo_runq_now();
    if (now - nemo_core_of(core)->gnode_swept >= nemo_cnt_freq()) {
        nemo_core_of(core)->gnode_swept = now;
        nemo_gnode_sweep(core);
    }
    return nemo_gnode_lookup(q, core, tg);
}
static void nemo_gnode_free(unsigned int core, struct nemo_gnode *g) {
    struct nemo_gnode **pp = g->orphan ? &nemo_core_of(core)->gorphans
        : &nemo_core_of(core)->gnodes[((uintptr_t)g->tg >> 6) % NEMO_GNODE_HASH];
    while (*pp && *pp != g) pp = &(*pp)->hnext;
    if (*pp) *pp = g->hnext;
    if (g->sh) {
        __atomic_fetch_sub(&g->sh->total, (int64_t)g->load, __ATOMIC_RELAXED);
        nemo_gshare_put(g->sh);
    }
    nemo_slab_free_block(g->heap);
    nemo_slab_free_block(g);
}
static void nemo_gnode_room(struct nemo_gnode *g) {
    if (g->n < g->cap) return;
    struct nemo_runq_ent *heap = slab_alloc_frame(2 * g->cap * sizeof(*heap));
    if (!heap) {
        _printk_sync("[NEMO-FATAL] no memory for a group's run queue\n");
        for (;;) __asm__ volatile("wfe");
    }
    __builtin_memcpy(heap, g->heap, g->n * sizeof(*heap));
    nemo_slab_free_block(g->heap);
    g->heap = heap;
    g->cap *= 2;
}

// Under the lock: `g` and each node above it given its share on this core
// (update_cfs_group), after its runnable weight here changed. A node with
// nothing runnable keeps its weight: it is in no level, and none is charged;
// so does an orphan. A weight is at least MIN_SHARES, and the node's lag
// against its parent level's average is scaled to it (reweight_entity).
static void nemo_gnode_reweight(struct nemo_runq *q, struct nemo_gnode *g) {
    for (; g; g = g->up) {
        uint64_t load = g->sum_w + g->run;
        if (!g->sh) continue;
        if (load != g->load) {
            __atomic_fetch_add(&g->sh->total, (int64_t)(load - g->load), __ATOMIC_RELAXED);
            g->load = load;
        }
        if (!load) continue;
        uint64_t shares = nemo_tg_weight(g->tg);
        int64_t total = __atomic_load_n(&g->sh->total, __ATOMIC_RELAXED);
        if (total < (int64_t)load) total = (int64_t)load;
        uint64_t w = shares * load / (uint64_t)total;
        if (w < 2u) w = 2u;
        if (w == g->w) continue;
        uint32_t old = g->w;
        g->w = (uint32_t)w;
        if (g->up && g->up->runc == g) g->up->run = g->w;
        struct nemo_lv lv = nemo_lv_parent(q, g);
        uint32_t at = g->queued ? nemo_lv_find(lv, g) : UINT32_MAX;
        struct nemo_runq_ent e;
        if (at != UINT32_MAX) {
            e = lv.heap[at];
            *lv.sum_wk -= (int64_t)e.w * (int64_t)(e.key - *lv.floor);
            *lv.sum_w -= e.w;
        }
        uint64_t avg = nemo_lv_avg(lv);
        int64_t lag = (int64_t)(avg - g->key) * (int64_t)old / (int64_t)w;
        g->key = avg - (uint64_t)lag;
        if (at != UINT32_MAX) {
            e.w = g->w;
            e.key = g->key;
            e.dkey = g->key + (uint64_t)sysctl_sched_base_slice * 1024u / g->w;
            *lv.sum_wk += (int64_t)e.w * (int64_t)(e.key - *lv.floor);
            *lv.sum_w += e.w;
            nemo_heap_place(lv.heap, *lv.n, at, e);
        }
    }
}

// Under the lock: a grouped task's frame into its group's level, and each node
// above it that was not queued into its parent's. A node keeps its key, as a
// group entity put back by put_prev_entity does; only when the task joins
// (woken or new) is it bounded to a slice and a tick of the level's average,
// as place_entity bounds lag: bounding it at every preemption took a heavy
// group's lag each time. A fair entry into an empty root starts the fair
// server's wait (dl_server_start).
static void nemo_runq_note_wait(unsigned int core, const struct nemo_runq_ent *e);
static void nemo_group_insert(struct nemo_runq *q, unsigned int core, void *frame,
                              bool placed) {
    void *t = ((struct TaskFrame *)frame)->virtual_task_struct;
    struct nemo_gnode *g = nemo_gnode_get(q, core, nemo_task_tg(t));
    struct nemo_runq_ent e = { .rank = 1u, .frame = frame, .since = nemo_runq_now() };
    e.key = nemo_task_vkey(t);
    if (placed) {
        uint64_t key = nemo_lv_avg_curr(q, core, g);
        *nemo_task_vkey_offset(t) += key - e.key;
        e.key = key;
        *nemo_task_vlag_state(t) = NEMO_VLAG_PLACED;
        e.dkey = e.key + nemo_task_vslice(t);
    } else {
        e.dkey = nemo_task_dkey(t, e.key);
    }
    e.w = (uint32_t)(nemo_task_weight(t) >> 10);
    nemo_gnode_room(g);
    nemo_lv_add(nemo_lv_node(g), e);
    for (struct nemo_gnode *n = g; n && !n->queued; n = n->up) {
        struct nemo_lv lv = nemo_lv_parent(q, n);
        if (n->up) nemo_gnode_room(n->up), lv = nemo_lv_parent(q, n);
        else if (!q->sum_w) q->fair_since = nemo_runq_now();
        if (placed) {
            uint64_t avg = nemo_lv_avg_curr(q, core, n->up);
            int64_t lim = (int64_t)(((uint64_t)sysctl_sched_base_slice + NEMO_TICK_NSEC) * 1024u / n->w);
            int64_t off = (int64_t)(n->key - avg);
            n->key = avg + (uint64_t)(off < -lim ? -lim : off > lim ? lim : off);
        }
        n->last = e.since;
        struct nemo_runq_ent ge = {
            .rank = 1u, .w = n->w, .key = n->key,
            .dkey = n->key + (uint64_t)sysctl_sched_base_slice * 1024u / n->w,
            .frame = (void *)((uintptr_t)n | NEMO_GNODE_TAG), .since = e.since };
        nemo_lv_add(lv, ge);
        n->queued = 1;
    }
    nemo_gnode_reweight(q, g);
}

// An entry out of a level at a position, the floor left where it is: the entry is
// moving to another core, not running here.
static struct nemo_runq_ent nemo_lv_detach(struct nemo_lv lv, uint32_t at) {
    struct nemo_runq_ent e = nemo_heap_remove(lv.heap, lv.n, at);
    if (e.w) {
        *lv.sum_wk -= (int64_t)e.w * (int64_t)(e.key - *lv.floor);
        *lv.sum_w -= e.w;
    }
    return e;
}

// Under the lock: the first task under node `g`, taken out; each node left
// empty taken out of its parent's level (pick_next_entity down
// group_cfs_rq, and dequeue of a group that has nothing left). Without
// recursion (nemo_gnode_lookup). A node not left empty raises its parent's
// floor to its key, the key it was taken at.
static void *nemo_group_take(struct nemo_runq *q, unsigned int core, struct nemo_gnode *g,
                            struct nemo_gnode **leaf) {
    struct nemo_gnode *l = g;
    while (l->n && nemo_ent_is_group(&l->heap[0])) l = nemo_ent_group(&l->heap[0]);
    if (!l->n) {
        _printk_sync("[NEMO-FATAL] group node %p in the tree with nothing in it\n", l);
        for (;;) __asm__ volatile("wfe");
    }
    uint64_t level_floor = l->floor, node_key = l->key;
    uint32_t level_n = l->n;
    struct nemo_runq_ent e = nemo_lv_take(nemo_lv_node(l), 0);
    nemo_note_level_floor = level_floor; nemo_note_node_key = node_key; nemo_note_level_n = level_n;
    nemo_runq_note_wait(core, &e);
    *leaf = l;
    for (struct nemo_gnode *c = l; c != g; c = c->up) {
        struct nemo_gnode *n = c->up;
        if (!c->n) {
            struct nemo_lv lv = nemo_lv_node(n);
            uint32_t at = nemo_lv_find(lv, c);
            if (at != UINT32_MAX) nemo_lv_take(lv, at);
            c->queued = 0;
        } else if ((int64_t)(c->key - n->floor) > 0) {
            n->sum_wk -= (int64_t)n->sum_w * (int64_t)(c->key - n->floor);
            n->floor = c->key;
        }
    }
    return e.frame;
}

// Under the lock: the task at position `at` of the leaf node `leaf` out of its
// level, for another core; each node it leaves empty leaves its parent's level
// too, and no floor rises. The balance takes from the end of the level, the
// entries that would wait longest.
static void *nemo_group_detach(struct nemo_runq *q, struct nemo_gnode *leaf, uint32_t at) {
    struct nemo_runq_ent e = nemo_lv_detach(nemo_lv_node(leaf), at);
    for (struct nemo_gnode *c = leaf; !c->n && c->queued;) {
        struct nemo_lv lv = nemo_lv_parent(q, c);
        uint32_t i = nemo_lv_find(lv, c);
        if (i != UINT32_MAX) nemo_lv_detach(lv, i);
        c->queued = 0;
        if (!c->up) break;
        c = c->up;
    }
    nemo_gnode_reweight(q, leaf);
    return e.frame;
}

// Under the lock, n > 0: the task the queue's entry `at` stands for -- the
// first under it when it is a group's node -- without taking it.
static void *nemo_runq_ent_task(struct nemo_runq *q, uint32_t at) {
    const struct nemo_runq_ent *e = &q->heap[at];
    while (nemo_ent_is_group(e)) {
        struct nemo_gnode *g = nemo_ent_group(e);
        if (!g->n) return NULL;
        e = &g->heap[0];
    }
    return ((struct TaskFrame *)e->frame)->virtual_task_struct;
}

// update_curr at each level above a task leaving `core` after running
// `delta_ns` there, from the node it was picked from: each node has its key
// moved on by the time at its own weight, and its place in its parent's
// level kept. Then the task no longer runs under them (put_prev_entity), and
// they are reweighted.
static void nemo_group_charge(unsigned int core, struct nemo_gnode *leaf, uint64_t delta_ns) {
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    uint64_t daif = nemo_runq_lock(q);
    for (struct nemo_gnode *g = leaf; g; g = g->up) {
        g->run = 0;
        g->runc = NULL;
        g->last = nemo_runq_now();
        if (!delta_ns) continue;
        uint64_t dk = delta_ns * 1024u / g->w;
        if (!g->queued) {
            g->key += dk;
            continue;
        }
        struct nemo_lv lv = nemo_lv_parent(q, g);
        uint32_t at = nemo_lv_find(lv, g);
        if (at == UINT32_MAX) continue;
        struct nemo_runq_ent e = lv.heap[at];
        *lv.sum_wk += (int64_t)e.w * (int64_t)dk;
        e.key += dk;
        e.dkey += dk;
        g->key = e.key;
        nemo_heap_place(lv.heap, *lv.n, at, e);
    }
    nemo_gnode_reweight(q, leaf);
    nemo_runq_note_top(q);
    nemo_runq_unlock(q, daif);
}

// A task leaving `core`, after its class's update_curr: the time since its
// pick, charged to the nodes it was picked under there.
static void nemo_group_leave(unsigned int core, void *t) {
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    if (p->task != t || !p->leaf) return;
    uint64_t exec = *(volatile uint64_t *)((char *)t + NEMO_TASK_SE_SUM_EXEC_OFFSET);
    uint64_t delta = exec - p->exec0;
    struct nemo_gnode *leaf = p->leaf;
    p->leaf = NULL;
    nemo_group_charge(core, leaf, (int64_t)delta > 0 ? delta : 0);
}

// A fair entry into a queue with none starts the fair server's wait
// (dl_server_start).
static void nemo_runq_push_at(unsigned int core, void *frame, bool placed, bool head) {
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    uint64_t daif = nemo_runq_lock(q);
    if (q->n == NEMO_RUNQ_CAP) {
        nemo_runq_unlock(q, daif);
        _printk_sync("[NEMO-FATAL] run queue of core %u is full\n", core);
        for (;;) __asm__ volatile("wfe");
    }
    void *task = ((struct TaskFrame *)frame)->virtual_task_struct;
    if (nemo_task_grouped(task)) {
        nemo_group_insert(q, core, frame, placed);
        nemo_runq_note_top(q);
        nemo_runq_unlock(q, daif);
        send_event_multicore();
        nemo_kick_idle(core);
        return;
    }
    struct nemo_runq_ent e = nemo_runq_entry(q, frame, placed, head);
    e.since = nemo_runq_now();
    {
        uint32_t n = q->n;
        nemo_heap_insert(q->heap, &n, e);
        q->n = n;
    }
    if (e.rank == 0 && q->rt_n++ == 0)
        nemo_mask_set(nemo_rt_overload.bits, core);
    if (e.w) {
        if (!q->sum_w) q->fair_since = nemo_runq_now();
        q->sum_wk += (int64_t)e.w * (int64_t)(e.key - q->floor);
        q->sum_w += e.w;
    }
    nemo_runq_note_top(q);
    nemo_runq_unlock(q, daif);
    send_event_multicore();
    nemo_kick_idle(core);
}

static void nemo_runq_push(unsigned int core, void *frame, bool placed) {
    nemo_runq_push_at(core, frame, placed, false);
}

// A task preempted goes back ahead of the others of its priority, as a
// SCHED_FIFO task preempted stays at the head of its list.
static void nemo_runq_push_head(unsigned int core, void *frame) {
    nemo_runq_push_at(core, frame, false, true);
}

// Under the lock, n > 0: which entry goes next -- the first in order;
// while the fair server runs, the first fair task.
static bool nemo_fair_served(struct nemo_runq *q);
static uint32_t nemo_runq_next_at(struct nemo_runq *q) {
    uint32_t at = 0;
    if (q->heap[0].rank == 0 && q->sum_w && nemo_fair_served(q)) {
        for (uint32_t j = 1; j < q->n; ++j)
            if (q->heap[j].rank == 1 &&
                (at == 0 || nemo_runq_before(&q->heap[j], &q->heap[at])))
                at = j;
    }
    return at;
}

// Under the lock: entry at out, the floor raised to its key. A group's node
// gives its first task and leaves the root level only once it is empty, and
// the floor follows its key.
static void *nemo_runq_take_at(struct nemo_runq *q, uint32_t at) {
    if (nemo_ent_is_group(&q->heap[at])) {
        unsigned int core = nemo_core_from_runq(q)->cpu;
        struct nemo_gnode *g = nemo_ent_group(&q->heap[at]);
        uint64_t key = q->heap[at].key;
        struct nemo_gnode *leaf = g;
        void *frame = nemo_group_take(q, core, g, &leaf);
        if (!g->n) {
            uint32_t n = q->n;
            struct nemo_runq_ent e = nemo_heap_remove(q->heap, &n, at);
            q->n = n;
            q->sum_wk -= (int64_t)e.w * (int64_t)(e.key - q->floor);
            q->sum_w -= e.w;
            g->queued = 0;
        }
        if ((int64_t)(key - q->floor) > 0) {
            q->sum_wk -= (int64_t)q->sum_w * (int64_t)(key - q->floor);
            q->floor = key;
            __atomic_store_n(&nemo_core_of(core)->pick.floor, key, __ATOMIC_RELAXED);
        }
        nemo_gnode_reweight(q, leaf);
        nemo_runq_note_top(q);
        return frame;
    }
    uint32_t n = q->n;
    struct nemo_runq_ent top = nemo_heap_remove(q->heap, &n, at);
    q->n = n;
    if (top.rank == 0 && --q->rt_n == 0)
        nemo_mask_clear(nemo_rt_overload.bits, nemo_core_from_runq(q)->cpu);
    if (top.w) {
        q->sum_wk -= (int64_t)top.w * (int64_t)(top.key - q->floor);
        q->sum_w -= top.w;
    }
    if (top.rank == 1 && (int64_t)(top.key - q->floor) > 0) {
        q->sum_wk -= (int64_t)q->sum_w * (int64_t)(top.key - q->floor);
        q->floor = top.key;
        __atomic_store_n(&nemo_core_from_runq(q)->pick.floor, top.key, __ATOMIC_RELAXED);
    }
    nemo_runq_note_wait(nemo_core_from_runq(q)->cpu, &top);
    nemo_runq_note_top(q);
    return top.frame;
}

// Under the lock, n > 0: the next entry out.
static void *nemo_runq_take(struct nemo_runq *q) {
    return nemo_runq_take_at(q, nemo_runq_next_at(q));
}

// Under the lock, after the queue changed: which cores may run its first task.
static bool nemo_task_allowed_on(const void *task, unsigned int core);
static void nemo_task_allowed_cores(const void *task, unsigned long *out, unsigned int words);
// Only the words that hold a core brought up are written or read.
static inline unsigned int nemo_core_words(void) {
    return (nemo_cores_end() + 63u) / 64u;
}
static void nemo_runq_note_top(struct nemo_runq *q) {
    unsigned int words = nemo_core_words();
    void *t = q->n ? nemo_runq_ent_task(q, 0) : NULL;
    if (t) {
        nemo_task_allowed_cores(t, q->top_cores.bits, words);
        return;
    }
    for (unsigned int w = 0; w < words; ++w)
        __atomic_store_n(&q->top_cores.bits[w], q->n ? ~0UL : 0UL, __ATOMIC_RELAXED);
}

static bool nemo_task_allowed_on(const void *task, unsigned int core);

// For a switch-out: with the inbox empty, the entry this queue gives up next
// (not the first while the fair server runs) if it is another task last on
// this CPU, allowed here, ahead of a fair task going back at `self_key`, and no
// real-time task elsewhere comes first. A grouped task goes back at its top
// node's key; when what comes next is that node, the two are compared one level
// down, the task's key against the node's first entry, and so on down its path.
// The group has been charged and the task accounted by now. Taken from the
// queue; NULL otherwise.
static struct TaskFrame *nemo_switch_take_next(unsigned int core, void *prev,
                                               const uint64_t *self_key) {
    if (nemo_inbox_pending(core)) return NULL;
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    if (!__atomic_load_n(&q->n, __ATOMIC_RELAXED)) return NULL;
    uint64_t daif = nemo_runq_lock(q);
    struct TaskFrame *frame = NULL;
    struct nemo_gnode *path[16];
    int np = 0;
    if (self_key && nemo_task_grouped(prev)) {
        for (struct nemo_gnode *g = nemo_gnode_find(core, nemo_task_tg(prev)); g; g = g->up) {
            if (np == 16) {
                np = 0;
                break;
            }
            path[np++] = g;
        }
        if (!np) {
            nemo_runq_unlock(q, daif);
            return NULL;
        }
    }
    if (q->n) {
        uint32_t at = nemo_runq_next_at(q);
        void *t = nemo_runq_ent_task(q, at);
        int32_t limit = q->heap[at].rank == 0 ? (int32_t)q->heap[at].key : NEMO_MAX_RT_PRIO;
        bool before = !self_key || q->heap[at].rank == 0;
        if (!before) {
            const struct nemo_runq_ent *e = &q->heap[at];
            uint64_t sk = np ? path[np - 1]->key : *self_key;
            for (int lvl = np - 1; lvl >= 0 && nemo_ent_is_group(e) &&
                                   nemo_ent_group(e) == path[lvl];) {
                if (!path[lvl]->n) break;
                e = &path[lvl]->heap[0];
                sk = --lvl >= 0 ? path[lvl]->key : nemo_task_vkey(prev);
            }
            before = (int64_t)(e->key - sk) < 0;
        }
        if (t && t != prev && NEMO_TASK_U32(t, NEMO_TASK_TI_CPU_OFFSET) == core &&
            nemo_rq_tracks(core, t) && nemo_task_allowed_on(t, core) &&
            !nemo_rt_pullable(core, limit) && before)
            frame = nemo_runq_take_at(q, at);
    }
    nemo_runq_unlock(q, daif);
    return frame;
}

// Whether another core's queue holds a real-time task, waiting behind a
// priority at least its own, that comes before `limit` and may run here:
// what nemo_rt_pull would take. Racy reads, as rt_overload_count is read.
static bool nemo_rt_pullable(unsigned int core, int32_t limit) {
    for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c) {
        if (c == core || !nemo_mask_test(nemo_rt_overload.bits, c)) continue;
        struct nemo_runq *q = &nemo_core_of(c)->runq;
        if (!__atomic_load_n(&q->n, __ATOMIC_RELAXED) || q->heap[0].rank) continue;
        int32_t prio = (int32_t)q->heap[0].key;
        void *t = ((struct TaskFrame *)q->heap[0].frame)->virtual_task_struct;
        if (prio < limit && nemo_core_prio(c) <= prio && t && nemo_task_allowed_on(t, core))
            return true;
    }
    return false;
}

// pull_rt_task: a real-time task queued on another core, behind a priority
// at least its own running there, that comes before what this core would
// run next -- the first of them. Taken from that queue; NULL if none.
// Candidates are read without locks and checked again under their queue's.
static void *nemo_rt_pull(unsigned int core) {
    unsigned int end = nemo_cores_end();
    struct nemo_cpumask over;
    bool any = false;
    for (unsigned int w = 0; w < (end + 63u) / 64u; ++w) {
        over.bits[w] = __atomic_load_n(&nemo_rt_overload.bits[w], __ATOMIC_RELAXED);
        any |= over.bits[w] != 0;
    }
    if (!any) return NULL;
    nemo_mask_clear(over.bits, core);
    struct nemo_runq *mine = &nemo_core_of(core)->runq;
    int32_t limit = NEMO_MAX_PRIO;
    if (__atomic_load_n(&mine->n, __ATOMIC_RELAXED))
        limit = mine->heap[0].rank == 0 ? (int32_t)mine->heap[0].key : NEMO_MAX_RT_PRIO;
    for (;;) {
        unsigned int from = NEMO_NR_CPUS;
        int32_t best = limit;
        for (unsigned int c = 0; c < end; ++c) {
            if (!nemo_mask_test(over.bits, c)) continue;
            struct nemo_runq *q = &nemo_core_of(c)->runq;
            if (!__atomic_load_n(&q->n, __ATOMIC_RELAXED) || q->heap[0].rank) continue;
            int32_t prio = (int32_t)q->heap[0].key;
            if (prio < best && nemo_core_prio(c) <= prio) { from = c; best = prio; }
        }
        if (from == NEMO_NR_CPUS) return NULL;
        nemo_mask_clear(over.bits, from);
        struct nemo_runq *q = &nemo_core_of(from)->runq;
        uint64_t daif = nemo_runq_lock(q);
        void *frame = NULL;
        if (q->n && q->heap[0].rank == 0 && (int32_t)q->heap[0].key == best &&
            nemo_runq_next_at(q) == 0) {
            void *t = ((struct TaskFrame *)q->heap[0].frame)->virtual_task_struct;
            if (t && nemo_task_allowed_on(t, core)) frame = nemo_runq_take_at(q, 0);
        }
        nemo_runq_unlock(q, daif);
        if (frame) return frame;
    }
}

// Runs this core's first runnable task, or a real-time one another core's
// queue holds that comes before it; 0 when there is none.
int nemo_runq_run(int core) {
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    void *frame = nemo_rt_pull((unsigned int)core);
    if (frame) {
        nemo_runq_stolen++;
        nemo_dispatch_cps_frame(frame);
        return 1;
    }
    if (!__atomic_load_n(&q->n, __ATOMIC_RELAXED)) return 0;
    uint64_t daif = nemo_runq_lock(q);
    frame = q->n ? nemo_runq_take(q) : NULL;
    nemo_runq_unlock(q, daif);
    if (!frame) return 0;
    nemo_dispatch_cps_frame(frame);
    return 1;
}

// An idle core takes another core's first task, if that task may run here:
// the entry the queue gives up next (nemo_switch_take_next). A fair task
// takes its lag on the victim, still queued there, and is placed by it
// here, as load balancing's detach and attach do (nemo_moving_lag). A
// grouped task's key is its group level's, placed afresh when it is queued
// again.
int nemo_runq_steal(int core) {
    unsigned int end = nemo_cores_end();
    for (unsigned int i = 1; i < end; ++i) {
        unsigned int victim = (unsigned int)(core + i) % end;
        struct nemo_core *v = nemo_core_of(victim);
        if (!v) continue;
        struct nemo_runq *q = &v->runq;
        if (!__atomic_load_n(&q->n, __ATOMIC_RELAXED)) continue;
        uint64_t daif = nemo_runq_lock(q);
        void *frame = NULL, *moved = NULL;
        int64_t lag = 0;
        if (q->n) {
            uint32_t at = nemo_runq_next_at(q);
            bool group = nemo_ent_is_group(&q->heap[at]);
            void *t = nemo_runq_ent_task(q, at);
            if (!t || nemo_task_allowed_on(t, (unsigned int)core)) {
                if (t && !group && q->heap[at].rank == 1) {
                    moved = t;
                    lag = nemo_moving_lag(victim, t, true);
                }
                frame = nemo_runq_take_at(q, at);
            }
        }
        nemo_runq_unlock(q, daif);
        if (moved) {
            *nemo_task_vkey_offset(moved) +=
                nemo_key_at_lag(moved, (unsigned int)core, lag) - nemo_task_vkey(moved);
            *nemo_task_vlag_state(moved) = NEMO_VLAG_PLACED;
        }
        if (frame) {
            nemo_runq_stolen++;
            nemo_dispatch_cps_frame(frame);
            return 1;
        }
    }
    return 0;
}


// Under the lock: the entry at `at` out without being run, for another core.
// The floor stays: it is the key of the last task this queue gave a CPU.
static void *nemo_runq_detach_at(struct nemo_runq *q, uint32_t at) {
    uint32_t n = q->n;
    struct nemo_runq_ent e = nemo_heap_remove(q->heap, &n, at);
    q->n = n;
    q->sum_wk -= (int64_t)e.w * (int64_t)(e.key - q->floor);
    q->sum_w -= e.w;
    return e.frame;
}

// Busy cores balance as Linux's periodic balancing does, every busy interval
// (4 ms times busy_factor 16 for four CPUs): a core pulls from the core with
// the most queued fair weight, averaged per tick as PELT averages load, once
// that is past 117% of its own (imbalance_pct). It takes half the difference,
// at most 32 tasks (sysctl_sched_nr_migrate), the last in that queue's order
// first, none cache hot.
#define NEMO_BALANCE_INTERVAL_MS 64u
#define NEMO_BALANCE_MIGRATE 32u
#define NEMO_BALANCE_IMBALANCE_PCT 117u
#define NEMO_LOAD_AVG_SHIFT 3u
extern unsigned int sysctl_sched_migration_cost;

// task_hot: a task that ran on `core` within the migration cost keeps its
// caches there and is not pulled.
static bool nemo_task_hot(void *t, unsigned int core) {
    int64_t delta = (int64_t)(NEMO_U64(nemo_cpu_rq(core), NEMO_RQ_CLOCK_TASK_OFFSET) -
                              NEMO_U64(NEMO_SE(t), NEMO_SE_EXEC_START_OFFSET));
    return delta < (int64_t)sysctl_sched_migration_cost;
}

static void nemo_runq_balance_tasks(unsigned int core) {
    struct nemo_runq *mine = &nemo_core_of(core)->runq;
    uint64_t own = mine->load_avg, most = own;
    unsigned int victim = NEMO_NR_CPUS;
    for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c) {
        struct nemo_core *k = nemo_core_of(c);
        uint64_t l = k ? k->runq.load_avg : 0;
        if (c != core && l > most) { most = l; victim = c; }
    }
    if (victim == NEMO_NR_CPUS || most - own < (2u * (NEMO_NICE_0_LOAD >> 10) << 10) ||
        most * 100u <= own * NEMO_BALANCE_IMBALANCE_PCT)
        return;
    uint64_t own_now = __atomic_load_n(&mine->sum_w, __ATOMIC_RELAXED);
    uint64_t most_now = __atomic_load_n(&nemo_core_of(victim)->runq.sum_w, __ATOMIC_RELAXED);
    if (most_now <= own_now) return;
    uint64_t want = (most_now - own_now) / 2u, got = 0;
    if (want > (most - own) >> 11) want = (most - own) >> 11;
    void *frames[NEMO_BALANCE_MIGRATE];
    int64_t lags[NEMO_BALANCE_MIGRATE];
    uint32_t k = 0;
    struct nemo_runq *q = &nemo_core_of(victim)->runq;
    uint64_t daif = nemo_runq_lock(q);
    for (uint32_t i = q->n; i-- > 0 && k < NEMO_BALANCE_MIGRATE && got < want;) {
        const struct nemo_runq_ent *e = &q->heap[i];
        if (e->rank != 1 || !e->w || nemo_ent_is_group(e) || got + e->w > want) continue;
        void *t = ((struct TaskFrame *)e->frame)->virtual_task_struct;
        if (!t || nemo_task_grouped(t) ||
            *(const volatile uint16_t *)((const char *)t + NEMO_TASK_MIGRATION_DISABLED_OFFSET) ||
            !nemo_task_allowed_on(t, core) || nemo_task_hot(t, victim))
            continue;
        got += e->w;
        lags[k] = nemo_moving_lag(victim, t, true);
        frames[k++] = nemo_runq_detach_at(q, i);
    }
    if (k) nemo_runq_note_top(q);
    nemo_runq_unlock(q, daif);
    for (uint32_t j = 0; j < k; ++j) {
        void *t = ((struct TaskFrame *)frames[j])->virtual_task_struct;
        *nemo_task_vkey_offset(t) += nemo_key_at_lag(t, core, lags[j]) - nemo_task_vkey(t);
        *nemo_task_vlag_state(t) = NEMO_VLAG_PLACED;
        nemo_runq_push(core, frames[j], true);
    }
    nemo_runq_balanced += k;
}

// load_balance for the tasks of a group. A group weighs its shares however many
// tasks it holds, so no two cores' root levels differ by the two tasks the
// check above asks for, and a group that a fork storm put on one core stayed
// there. The group's own level is compared instead, by the tasks in it,
// against this core's level of the same group, and tasks come from the end of
// the victim's level. Only a group whose level holds tasks directly is
// balanced; one that holds other groups is not.
static void nemo_runq_balance_groups(unsigned int core) {
    void *frames[NEMO_BALANCE_MIGRATE];
    uint32_t k = 0;
    for (unsigned int c = 0, end = nemo_cores_end(); c < end && k < NEMO_BALANCE_MIGRATE; ++c) {
        struct nemo_core *kc = nemo_core_of(c);
        if (c == core || !kc || !__atomic_load_n(&kc->runq.n, __ATOMIC_RELAXED)) continue;
        struct nemo_runq *q = &kc->runq;
        uint64_t daif = nemo_runq_lock(q);
        for (uint32_t i = q->n; i-- > 0 && k < NEMO_BALANCE_MIGRATE;) {
            if (i >= q->n || !nemo_ent_is_group(&q->heap[i])) continue;
            struct nemo_gnode *theirs = nemo_ent_group(&q->heap[i]);
            struct nemo_gnode *mine = nemo_gnode_find(core, theirs->tg);
            uint64_t far = theirs->sum_w, near = mine ? mine->sum_w + mine->run : 0;
            if (far <= near + (2u * NEMO_NICE_0_LOAD >> 10) ||
                far * 100u <= near * NEMO_BALANCE_IMBALANCE_PCT)
                continue;
            uint64_t want = (far - near) / 2u;
            for (uint32_t j = theirs->n; j-- > 0 && want && k < NEMO_BALANCE_MIGRATE;) {
                if (j >= theirs->n || nemo_ent_is_group(&theirs->heap[j])) continue;
                void *t = ((struct TaskFrame *)theirs->heap[j].frame)->virtual_task_struct;
                uint64_t w = theirs->heap[j].w;
                if (!t || !w || w > want ||
                    *(const volatile uint16_t *)((const char *)t + NEMO_TASK_MIGRATION_DISABLED_OFFSET) ||
                    !nemo_task_allowed_on(t, core) || nemo_task_hot(t, c))
                    continue;
                want -= w;
                frames[k++] = nemo_group_detach(q, theirs, j);
            }
        }
        if (k) nemo_runq_note_top(q);
        nemo_runq_unlock(q, daif);
    }
    for (uint32_t j = 0; j < k; ++j) nemo_runq_push(core, frames[j], true);
    nemo_runq_balanced += k;
}

static void nemo_runq_balance(unsigned int core) {
    struct nemo_runq *mine = &nemo_core_of(core)->runq;
    uint64_t now = nemo_runq_now();
    if (now < mine->next_sample) return;
    mine->next_sample = now + nemo_cnt_freq() * NEMO_TICK_NSEC / 1000000000ULL;
    uint64_t avg = mine->load_avg;
    mine->load_avg = avg - (avg >> NEMO_LOAD_AVG_SHIFT) +
                     (__atomic_load_n(&mine->sum_w, __ATOMIC_RELAXED) << 10 >> NEMO_LOAD_AVG_SHIFT);
    if (now < mine->next_balance) return;
    mine->next_balance = now + nemo_cnt_freq() * NEMO_BALANCE_INTERVAL_MS / 1000u;
    nemo_runq_balance_tasks(core);
    nemo_runq_balance_groups(core);
}


extern void arch_smp_send_reschedule(struct TaskFrame *frame);

static uint64_t nemo_cnt_freq(void) {
    static uint64_t f;
    if (!f) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f;
}

// wakeup_preempt_rt and the fair class's yielding to real time: whether the
// real-time task first in q's order, `top`, preempts a task of `prio` -- a
// fair task unless the fair server runs, a real-time one of lower priority.
static inline bool nemo_rt_first_preempts(struct nemo_runq *q,
                                          const struct nemo_runq_ent *top, int32_t prio) {
    return prio >= NEMO_MAX_RT_PRIO ? !nemo_fair_served(q) : (int32_t)top->key < prio;
}

// wakeup_preempt for a real-time task woken while its core was between tasks:
// the wake-up asked no task to reschedule, and the core went on to an inbox
// continuation, a fair task spinning past the woken one until the tick. The
// task picked yields as it would have. The fence pairs with the waker's
// (nemo_kick_idle), so one of the two sees the other; the queue's first entry
// is read without its lock.
static void nemo_pick_yields_to_rt(unsigned int core, void *next) {
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&q->n, __ATOMIC_RELAXED)) return;
    struct nemo_runq_ent top = q->heap[0];
    if (top.rank == 0 &&
        nemo_rt_first_preempts(q, &top, *(volatile int32_t *)((char *)next + NEMO_TASK_PRIO_OFFSET)))
        nemo_resched_task(next);
}

// EEVDF's slice protection (set_protect_slice, RUN_TO_PARITY): the pick may
// not be preempted by a wake-up before min(deadline - vruntime, a base slice at
// its weight), from the accounting update_curr keeps, since a
// running task has no se->vprot. A grouped task's earlier run is charged
// first; it runs under each node of its path, reweighted. Picking a fair task
// restarts the fair server's wait, but not the idle task: every switch-out
// names it, and counting that let real-time tasks starve fair ones.
static void nemo_note_pick(unsigned int core, void *next, void *idle) {
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    if (p->leaf) nemo_group_leave(core, p->task);
    uint64_t now = nemo_runq_now();
    if (next == idle) {
        __atomic_store_n(&p->prio, NEMO_MAX_PRIO, __ATOMIC_RELAXED);
        __atomic_store_n(&p->at, 0, __ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&p->prio, *(volatile int32_t *)((char *)next + NEMO_TASK_PRIO_OFFSET),
                     __ATOMIC_RELAXED);
    if (*(volatile int32_t *)((char *)next + NEMO_TASK_PRIO_OFFSET) >= NEMO_MAX_RT_PRIO &&
        now >= nemo_core_of(core)->runq.fair_until)
        nemo_core_of(core)->runq.fair_since = now;
    uint64_t vr = *(volatile uint64_t *)((char *)next + NEMO_TASK_SE_VRUNTIME_OFFSET);
    uint64_t dl = *(volatile uint64_t *)((char *)next + NEMO_TASK_SE_DEADLINE_OFFSET);
    uint64_t w = *(volatile unsigned long *)((char *)next + NEMO_TASK_SE_WEIGHT_OFFSET);
    if (!w) w = NEMO_NICE_0_LOAD;
    uint64_t left_ns = (int64_t)(dl - vr) > 0 ? (dl - vr) * w / NEMO_NICE_0_LOAD : 0;
    if (left_ns > sysctl_sched_base_slice) left_ns = sysctl_sched_base_slice;
    p->protect_until = now + left_ns * nemo_cnt_freq() / 1000000000ULL;
    p->task = next;
    p->exec0 = *(volatile uint64_t *)((char *)next + NEMO_TASK_SE_SUM_EXEC_OFFSET);
    p->grouped = nemo_task_grouped(next);
    if (p->grouped) {
        struct nemo_runq *q = &nemo_core_of(core)->runq;
        uint64_t daif = nemo_runq_lock(q);
        struct nemo_gnode *leaf = nemo_gnode_get(q, core, nemo_task_tg(next)), *g = leaf;
        g->run = (uint32_t)(nemo_task_weight(next) >> 10);
        g->runc = NULL;
        for (; g->up; g = g->up) {
            g->up->run = g->w;
            g->up->runc = g;
        }
        p->leaf = leaf;
        nemo_gnode_reweight(q, leaf);
        uint32_t gw = g->w;
        p->vkey = g->key;
        nemo_runq_unlock(q, daif);
        p->weight = (uint64_t)gw << 10;
        p->dkey = p->vkey + (uint64_t)sysctl_sched_base_slice * 1024u / gw;
    } else {
        p->vkey = nemo_task_vkey(next);
        p->dkey = nemo_task_dkey(next, p->vkey);
        p->weight = w;
    }
    p->vmul = (NEMO_NICE_0_LOAD << 32) / p->weight;
    p->fair = *(volatile int32_t *)((char *)next + NEMO_TASK_PRIO_OFFSET) >= NEMO_MAX_RT_PRIO;
    __atomic_store_n(&p->at, now, __ATOMIC_RELEASE);
    nemo_pick_yields_to_rt(core, next);
}

// The curr of a core's run queue when a woken task should preempt it: when
// pick_eevdf over the curr and the queue would take it, as
// check_preempt_wakeup_fair asks. Eligible is a key not past the weighted
// average (avg_vruntime); an eligible curr keeps the core while its slice is
// protected. The pick line is read first, as a waker reads it for every core.
// NULL for an idle or real-time curr, a real-time task, or a long queue. A
// grouped task or curr is decided on their shared level once queued.
#define NEMO_PICK_SCAN 32u
static void *nemo_group_preemptible(unsigned int core, void *woken, const void *queued);
static void *nemo_core_preemptible(unsigned int core, void *woken,
                                   const void *queued, uint64_t wkey) {
    if (nemo_task_grouped(woken))
        return queued ? nemo_group_preemptible(core, woken, queued) : NULL;
    if (queued && __atomic_load_n(&nemo_core_of(core)->pick.grouped, __ATOMIC_RELAXED) &&
        *(volatile int32_t *)((char *)woken + NEMO_TASK_PRIO_OFFSET) >= NEMO_MAX_RT_PRIO)
        return nemo_group_preemptible(core, woken, queued);
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    uint64_t at = __atomic_load_n(&p->at, __ATOMIC_ACQUIRE);
    if (!at || !p->fair) return NULL;
    uint64_t now = nemo_runq_now();
    uint64_t ran_ns = nemo_ns_since(at, now);
    uint64_t cur_key = p->vkey + nemo_pick_vns(p, ran_ns);
    if ((int64_t)(wkey - cur_key) >= 0) return NULL;
    if (*(volatile int32_t *)((char *)woken + NEMO_TASK_PRIO_OFFSET) < NEMO_MAX_RT_PRIO)
        return NULL;
    void *cur = NEMO_RQ_FIELD(nemo_cpu_rq(core), NEMO_RQ_CURR_OFFSET);
    if (!cur || cur == NEMO_RQ_FIELD(nemo_cpu_rq(core), NEMO_RQ_IDLE_OFFSET))
        return NULL;
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    uint32_t n = __atomic_load_n(&q->n, __ATOMIC_RELAXED);
    if (n > NEMO_PICK_SCAN) return NULL;
    uint64_t cur_dkey = p->dkey;
    if ((int64_t)(cur_key - cur_dkey) >= 0)
        cur_dkey = cur_key + nemo_pick_vns(p, sysctl_sched_base_slice);
    uint64_t wdkey = wkey + nemo_task_vslice(woken);
    uint64_t floor = __atomic_load_n(&q->floor, __ATOMIC_RELAXED);
    int64_t sum_wk = q->sum_wk, sum_w = (int64_t)q->sum_w;
    int64_t cw = (int64_t)(p->weight >> 10);
    sum_wk += cw * (int64_t)(cur_key - floor);
    sum_w += cw;
    if (!queued) {
        int64_t ww = (int64_t)(*(volatile unsigned long *)((char *)woken +
                               NEMO_TASK_SE_WEIGHT_OFFSET) >> 10);
        sum_wk += ww * (int64_t)(wkey - floor);
        sum_w += ww;
    }
#define NEMO_ELIGIBLE(k) (sum_wk >= (int64_t)((k) - floor) * sum_w)
    if (!NEMO_ELIGIBLE(wkey)) return NULL;
    if (NEMO_ELIGIBLE(cur_key) &&
        (now < p->protect_until || (int64_t)(wdkey - cur_dkey) >= 0))
        return NULL;
    for (uint32_t i = 0; i < n; ++i) {
        const struct nemo_runq_ent *e = &q->heap[i];
        if (e->frame == queued) continue;
        if (e->rank == 0) return NULL;
        if (NEMO_ELIGIBLE(e->key) && (int64_t)(e->dkey - wdkey) < 0) return NULL;
    }
#undef NEMO_ELIGIBLE
    return cur;
}

// check_preempt_wakeup_fair for a task queued on `core`, it or the curr
// grouped: the level
// where its path and the curr's meet (find_matching_se), and there the
// same EEVDF test as above between the two entities on that level -- each
// a task, or the node of a group on its path -- the curr's key moved on by
// the time it has run since its pick. Under the queue's lock: the levels
// are the core's. A curr outside any group meets it at the root level.
static void *nemo_group_preemptible(unsigned int core, void *woken, const void *queued) {
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    uint64_t at = __atomic_load_n(&p->at, __ATOMIC_ACQUIRE);
    if (!at || !p->fair) return NULL;
    void *cur = NEMO_RQ_FIELD(nemo_cpu_rq(core), NEMO_RQ_CURR_OFFSET);
    if (!cur || cur == NEMO_RQ_FIELD(nemo_cpu_rq(core), NEMO_RQ_IDLE_OFFSET))
        return NULL;
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    void *res = NULL;
    uint64_t daif = nemo_runq_lock(q);
    struct nemo_gnode *cpath[16], *wl, *lvl, *went = NULL;
    uint32_t nc = 0, i;
    if ((q->n && q->heap[0].rank == 0) || p->task != cur) goto out;
    if (nemo_task_grouped(cur) && !p->leaf) goto out;
    for (struct nemo_gnode *x = p->leaf; nc < 15; x = x->up) {
        cpath[nc++] = x;
        if (!x) break;
    }
    if (cpath[nc - 1]) goto out;
    wl = NULL;
    if (nemo_task_grouped(woken) && !(wl = nemo_gnode_find(core, nemo_task_tg(woken))))
        goto out;
    for (lvl = wl;; went = lvl, lvl = lvl->up) {
        for (i = 0; i < nc && cpath[i] != lvl; ++i) {}
        if (i < nc) break;
    }
    {
        struct nemo_lv lv = lvl ? nemo_lv_node(lvl) : nemo_lv_root(q);
        if (*lv.n > NEMO_PICK_SCAN) goto out;
        uint64_t now = nemo_runq_now();
        uint64_t ran_ns = nemo_ns_since(at, now);
        uint64_t floor = *lv.floor;
        int64_t sum_wk = *lv.sum_wk, sum_w = (int64_t)*lv.sum_w;
        struct nemo_gnode *cn = i ? cpath[i - 1] : NULL;
        uint64_t ck, cdk;
        uint32_t cw;
        nemo_lv_add_curr(p, cur, lvl, cn, ran_ns, floor, &sum_wk, &sum_w, &ck, &cdk, &cw);
        const void *wframe = went ? (const void *)((uintptr_t)went | NEMO_GNODE_TAG) : queued;
        uint64_t wk = 0, wdk = 0;
        for (i = 0; i < *lv.n && lv.heap[i].frame != wframe; ++i) {}
        if (i == *lv.n) goto out;
        wk = lv.heap[i].key;
        wdk = lv.heap[i].dkey;
#define NEMO_ELIGIBLE(k) (sum_wk >= (int64_t)((k) - floor) * sum_w)
        if (!NEMO_ELIGIBLE(wk)) goto out;
        if (NEMO_ELIGIBLE(ck) && (now < p->protect_until || (int64_t)(wdk - cdk) >= 0))
            goto out;
        const void *cframe = cn ? (const void *)((uintptr_t)cn | NEMO_GNODE_TAG) : NULL;
        for (i = 0; i < *lv.n; ++i) {
            const struct nemo_runq_ent *e = &lv.heap[i];
            if (e->frame == wframe || e->frame == cframe) continue;
            if (e->rank == 0) goto out;
            if (NEMO_ELIGIBLE(e->key) && (int64_t)(e->dkey - wdk) < 0) goto out;
        }
#undef NEMO_ELIGIBLE
        res = cur;
    }
out:
    nemo_runq_unlock(q, daif);
    return res;
}

// The priority a core runs at, as cpupri keeps it for find_lowest_rq: its
// curr's, NEMO_MAX_PRIO when it idles. While its fair server runs it
// runs a deadline entity, which no real-time task preempts: -1.
static int32_t nemo_core_prio(unsigned int core) {
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    if (!__atomic_load_n(&p->at, __ATOMIC_ACQUIRE)) return NEMO_MAX_PRIO;
    if (p->fair && nemo_runq_now() < nemo_core_of(core)->runq.fair_until) return -1;
    return (int32_t)__atomic_load_n(&p->prio, __ATOMIC_RELAXED);
}

// find_lowest_rq: of the cores a real-time task may run on, other than
// `skip`, the one running the lowest priority, if that is lower than the
// task's -- the core it last ran on, then this one, first among equals;
// NEMO_NR_CPUS if it preempts none.
static unsigned int nemo_rt_lowest(void *t, unsigned int skip) {
    int32_t prio = *(volatile int32_t *)((char *)t + NEMO_TASK_PRIO_OFFSET);
    unsigned int last = *(const uint32_t *)((char *)t + NEMO_TASK_TI_CPU_OFFSET);
    unsigned int here = get_core_id();
    unsigned int best = NEMO_NR_CPUS;
    int32_t best_prio = prio;
    for (unsigned int i = 0, end = nemo_cores_end(); i < end + 2; ++i) {
        unsigned int c = i == 0 ? last : i == 1 ? here : i - 2;
        if (c >= NEMO_NR_CPUS || c == skip || !nemo_core_is_up((int)c) ||
            !nemo_task_allowed_on(t, c))
            continue;
        int32_t cp = nemo_core_prio(c);
        if (cp > best_prio) { best = c; best_prio = cp; }
    }
    return best;
}

// smp_send_reschedule(to): Linux's own IPI, which that core takes as any
// interrupt (scheduler_ipi).
static void nemo_send_resched_ipi(unsigned int to) {
    unsigned int here = get_core_id();
    struct TaskFrame *f = nemo_call_frame(
        (const void *)arch_smp_send_reschedule,
        nemo_cps_frame_bytes((const void *)arch_smp_send_reschedule, 256), NULL,
        nemo_core_of(here)->ctx.current);
    if (!f) return;
    *(int64_t *)((char *)f + 48) = (int64_t)to;
    nemo_cps_call(nemo_trampoline, f);
}

// wake_up_idle_cpu: another core waiting in wfi (nemo_cpu_idle) for work
// just given to it is sent an IPI -- once per wait: the first to find it
// idling (1) marks it kicked (2). The fence orders the work's store before
// the read of `idling`, as the idle core's orders its store of `idling`
// before its look for work, so one of the two sees the other. A wait no
// kick reaches still ends at the next tick (HZ_PERIODIC).
static void nemo_kick_idle(unsigned int core) {
    if (!nemo_core_of(core) || core == get_core_id()) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t want = 1u;
    if (__atomic_load_n(&nemo_core_of(core)->ctx.idling, __ATOMIC_RELAXED) != 1u ||
        !__atomic_compare_exchange_n(&nemo_core_of(core)->ctx.idling, &want, 2u, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    nemo_send_resched_ipi(core);
}

// check_preempt_wakeup_fair for a task just queued on `to`: its curr asked to
// reschedule if the woken task should preempt it. `known`: the curr the
// placement already found preemptible (nemo_runnable), not asked again. A
// real-time task preempts a lower priority at once, as wakeup_preempt_rt does.
// No IPI goes to a curr asked already (kicked already) or to this core, which
// looks on its way out.
static void nemo_wake_preempt(unsigned int to, void *woken, const void *frame,
                              void *known) {
    void *cur = known ? known : nemo_core_preemptible(to, woken, frame, nemo_task_vkey(woken));
    if (!cur && *(volatile int32_t *)((char *)woken + NEMO_TASK_PRIO_OFFSET) <
                    nemo_core_prio(to)) {
        cur = NEMO_RQ_FIELD(nemo_cpu_rq(to), NEMO_RQ_CURR_OFFSET);
        if (cur == NEMO_RQ_FIELD(nemo_cpu_rq(to), NEMO_RQ_IDLE_OFFSET)) cur = NULL;
    }
    if (!cur || nemo_resched_task(cur)) return;
    unsigned int here = get_core_id();
    if (to == here) return;
    nemo_core_of(here)->perf.wake_kick++;
    nemo_send_resched_ipi(to);
}

// Where a woken or new task goes, as select_task_rq_fair and wake-up
// preemption choose: an idle core that may run it, in select_idle_sibling's
// order -- wake_cpu (prev_cpu, set by Linux's migration code),
// this one, any; for a real-time task the core running the lowest priority it
// preempts; else wake_cpu or this one if the task would preempt there at its
// placed key; else this one if it may,
// else the first that may. A fair task keeps its lag, placed at the average.
static void nemo_runnable(void *frame) {
    void *t = ((struct TaskFrame *)frame)->virtual_task_struct;
    unsigned int here = get_core_id();
    unsigned int to = here;
    void *pre_cur = NULL;
    if (t) {
        unsigned int last = nemo_task_wake_cpu(t);
        unsigned int idle = NEMO_NR_CPUS, pre = NEMO_NR_CPUS;
        uint64_t key_last = 0, key_here = 0;
        bool have_last = false, have_here = false;
#define NEMO_IDLE_FOR(c) (nemo_core_of(c) &&                                         \
                          __atomic_load_n(&nemo_core_of(c)->ctx.idling, __ATOMIC_RELAXED) && \
                          nemo_task_allowed_on(t, c))
        if (NEMO_IDLE_FOR(last))
            idle = last;
        else if (NEMO_IDLE_FOR(here))
            idle = here;
        else
            for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c)
                if (NEMO_IDLE_FOR(c)) {
                    idle = c;
                    break;
                }
#undef NEMO_IDLE_FOR
        if (idle == NEMO_NR_CPUS &&
            *(volatile int32_t *)((char *)t + NEMO_TASK_PRIO_OFFSET) < NEMO_MAX_RT_PRIO) {
            pre = nemo_rt_lowest(t, NEMO_NR_CPUS);
        } else if (idle == NEMO_NR_CPUS) {
            if (nemo_task_allowed_on(t, last)) {
                key_last = nemo_placed_key(t, last);
                have_last = true;
                if ((pre_cur = nemo_core_preemptible(last, t, NULL, key_last))) pre = last;
            }
            if (pre == NEMO_NR_CPUS && last != here && nemo_task_allowed_on(t, here)) {
                key_here = nemo_placed_key(t, here);
                have_here = true;
                if ((pre_cur = nemo_core_preemptible(here, t, NULL, key_here))) pre = here;
            }
        }
        if (idle < NEMO_NR_CPUS)
            to = idle;
        else if (pre < NEMO_NR_CPUS)
            to = pre;
        else if (!nemo_task_allowed_on(t, here)) {
            unsigned int end = nemo_cores_end();
            for (to = 0; to < end; ++to)
                if (nemo_task_allowed_on(t, to)) break;
            if (to == end) to = nemo_fallback_core(here);
        }
        if (*(volatile int32_t *)((char *)t + NEMO_TASK_PRIO_OFFSET) >= NEMO_MAX_RT_PRIO) {
            uint64_t key = have_last && to == last   ? key_last
                           : have_here && to == here ? key_here
                                                     : nemo_placed_key(t, to);
            *nemo_task_vkey_offset(t) += key - nemo_task_vkey(t);
        }
        *nemo_task_vlag_state(t) = NEMO_VLAG_PLACED;
        if (to != pre) pre_cur = NULL;
    }
    nemo_runq_push(to, frame, true);
    nemo_wake_preempt(to, t, frame, pre_cur);
}

// The fair server, deferred as Linux's is (dl_server with dl_defer): fair
// tasks that have waited the period less the runtime -- 950 ms of 1 s,
// fair_server_init's -- behind real-time ones run ahead of them for the
// runtime. Without it a real-time task that never sleeps starves every
// fair task on its core: ksoftirqd, the RCU kthreads, the shell that
// started it (LTP sched_football).
#define NEMO_FAIR_SERVER_RUNTIME_NS  (50ULL * 1000000ULL)
#define NEMO_FAIR_SERVER_PERIOD_NS   (1000ULL * 1000000ULL)
static bool nemo_fair_served(struct nemo_runq *q) {
    uint64_t now = nemo_runq_now(), f = nemo_cnt_freq();
    if (now < q->fair_until) return true;
    if ((int64_t)(now - q->fair_since) <
        (int64_t)((NEMO_FAIR_SERVER_PERIOD_NS - NEMO_FAIR_SERVER_RUNTIME_NS) * f / 1000000000ULL))
        return false;
    q->fair_until = now + NEMO_FAIR_SERVER_RUNTIME_NS * f / 1000000000ULL;
    q->fair_since = q->fair_until;
    return true;
}

// A core leaving Linux: the tasks its queue still holds go where they may
// run now, as Linux's balance_push sends a dying CPU's tasks away (one bound
// to it alone to an online CPU, select_fallback_rq's last resort).
static void nemo_runq_drain(unsigned int core) {
    struct nemo_runq *q = &nemo_core_of(core)->runq;
    for (;;) {
        uint64_t daif = nemo_runq_lock(q);
        void *frame = q->n ? nemo_runq_take(q) : NULL;
        nemo_runq_unlock(q, daif);
        if (!frame) return;
        nemo_runnable(frame);
    }
}

// Whether the running task has had its share: a real-time task waits
// queued ahead of a fair one, or the first fair task queued is a base slice
// behind it in vruntime. The queue's first entry is read without its lock.
// The fair server preempts real time, and a grouped curr is judged by its
// root-level entity's key moved on by the time run since.
static bool nemo_runq_owes(unsigned int core, void *task) {
    struct nemo_runq *q = &nemo_core_of(core)->runq;

    if (!__atomic_load_n(&q->n, __ATOMIC_RELAXED)) return false;
    struct nemo_runq_ent top = q->heap[0];
    int32_t prio = *(volatile int32_t *)((char *)task + NEMO_TASK_PRIO_OFFSET);
    if (prio < NEMO_MAX_RT_PRIO && q->sum_w && nemo_fair_served(q))
        return true;
    if (top.rank == 0) return nemo_rt_first_preempts(q, &top, prio);
    if (prio < NEMO_MAX_RT_PRIO) return false;
    struct nemo_pick *p = &nemo_core_of(core)->pick;
    if (p->grouped && p->task == task) {
        uint64_t ran_ns = nemo_ns_since(p->at, nemo_runq_now());
        uint64_t key = p->vkey + nemo_pick_vns(p, ran_ns);
        return (int64_t)(key - top.key) > (int64_t)sysctl_sched_base_slice;
    }
    return (int64_t)(nemo_task_vkey(task) - top.key) > (int64_t)sysctl_sched_base_slice;
}

// Work this core could take: its own inbox, or any queue it may steal from.
// Plain loads: an idle core must not write the cache lines busy cores use.
// Another core's queue is work here only when its first task may run here, as
// nemo_runq_steal takes it; counting any queued task woke every idle core at
// each enqueue to find nothing it may take (LTP starvation).
static bool nemo_core_has_work(unsigned int core) {
    if (nemo_inbox_pending(core)) return true;
    for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c) {
        struct nemo_core *k = nemo_core_of(c);
        if (!k) continue;
        if (__atomic_load_n(&k->queue.head, __ATOMIC_RELAXED) !=
            __atomic_load_n(&k->queue.tail, __ATOMIC_RELAXED))
            return true;
        if (c == core ? __atomic_load_n(&k->runq.n, __ATOMIC_RELAXED) != 0
                      : nemo_mask_test(k->runq.top_cores.bits, core))
            return true;
    }
    return false;
}


// Work waiting for this core's own event loop that a task going back to
// EL0 would otherwise pass: its inbox, which the loop takes before
// anything, and its event queue. Runnable tasks in its run queue are not:
// the task through the queue would be back in the inbox, ahead of them, and
// they get the core as Linux's do -- when this task blocks, or when the tick
// finds it owes them (nemo_runq_owes) and exit_to_user_mode schedules.
bool nemo_core_has_local_work(unsigned int core) {
    return nemo_inbox_pending(core) ||
           __atomic_load_n(&nemo_core_of(core)->queue.head, __ATOMIC_RELAXED) !=
               __atomic_load_n(&nemo_core_of(core)->queue.tail, __ATOMIC_RELAXED);
}

// Bounded multi-producer queue (Vyukov): a cell is free for position pos when
// its sequence equals pos, and holds a frame for the consumer when it equals
// pos + 1.
static void nemo_inbox_push(unsigned int core, void *frame) {
    struct nemo_inbox *q = &nemo_core_of(core)->inbox;
    uint64_t pos = __atomic_load_n(&q->enq, __ATOMIC_RELAXED);
    for (;;) {
        struct nemo_inbox_cell *c = &q->cell[pos % NEMO_INBOX_CELLS];
        uint64_t seq = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) +
                       pos % NEMO_INBOX_CELLS;
        int64_t dif = (int64_t)(seq - pos);
        if (dif == 0) {
            if (__atomic_compare_exchange_n(&q->enq, &pos, pos + 1, true,
                                            __ATOMIC_RELAXED,
                                            __ATOMIC_RELAXED)) {
                c->frame = frame;
                __atomic_store_n(&c->seq, pos + 1 - pos % NEMO_INBOX_CELLS,
                                 __ATOMIC_RELEASE);
                send_event_multicore();
                nemo_kick_idle(core);
                return;
            }
        } else if (dif < 0) {
            _printk_sync("[NEMO-FATAL] inbox of core %u is full\n", core);
            for (;;) __asm__ volatile("wfe");
        } else {
            pos = __atomic_load_n(&q->enq, __ATOMIC_RELAXED);
        }
    }
}

// Owner only. Runs one frame from this core's inbox; 0 when it was empty.
int nemo_inbox_run(int core) {
    struct nemo_inbox *q = &nemo_core_of(core)->inbox;
    struct TaskFrame *ready = q->ready;
    if (ready) {
        q->ready = NULL;
        nemo_dispatch_cps_frame(ready);
        return 1;
    }
    uint64_t pos = q->deq;
    struct nemo_inbox_cell *c = &q->cell[pos % NEMO_INBOX_CELLS];
    uint64_t seq = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE) +
                   pos % NEMO_INBOX_CELLS;
    if (seq != pos + 1) return 0;
    void *frame = c->frame;
    q->deq = pos + 1;
    __atomic_store_n(&c->seq, pos + NEMO_INBOX_CELLS - pos % NEMO_INBOX_CELLS,
                     __ATOMIC_RELEASE);
    nemo_dispatch_cps_frame(frame);
    return 1;
}

// Resume on this core: the pass's retry after a failed frame allocation,
// which can happen anywhere in Linux code, including inside a section that
// must not change CPU. A task returning to EL0 resumes on the core it ran on,
// through that core's inbox, which is not stolen from: through the shared
// queue an idle core took it after every syscall, migrating it each time. A
// task that is preempted still goes through __schedule's requeue, which
// other cores may take.
void nemo_el0_requeue_here(void *frame) {
    nemo_leave_cpu(frame);
    nemo_inbox_push(get_core_id(), frame);
}

void enqueue_task_here(void *frame) {
    nemo_leave_cpu(frame);
    nemo_inbox_push(get_core_id(), frame);
}


// Whether a task may run on a core: Linux's is_cpu_allowed. A core counts only
// once it is up as a Linux CPU (nemo_fallback_core places a task whose CPUs
// are all down). Then the task's cpumask, and the CPU's state while it goes
// down or comes up: a user task only on an active CPU; a kernel thread bound
// to that CPU alone or with migration disabled while it is online (one CPU in
// its mask stands for kthread.c's own KTHREAD_IS_PER_CPU); any other kernel
// thread while it is online and not dying.
extern const unsigned long __cpu_online_mask[], __cpu_active_mask[], __cpu_dying_mask[];
static inline bool nemo_cpu_in(const unsigned long *m, unsigned int core) {
    return nemo_mask_test(m, core);
}
static bool nemo_task_allowed_on(const void *task, unsigned int core) {
    if (!nemo_core_is_up((int)core)) return false;
    const unsigned long *mask =
        *(const unsigned long *const *)((const char *)task +
                                        NEMO_TASK_CPUS_PTR_OFFSET);
    if (!mask || !nemo_mask_test(mask, core)) return false;
    if (nemo_cpu_in(__cpu_active_mask, core)) return true;
    uint32_t flags = *(const volatile uint32_t *)((const char *)task + NEMO_TASK_FLAGS_OFFSET);
    if (!(flags & NEMO_PF_KTHREAD)) return false;
    if (*(const volatile uint16_t *)((const char *)task + NEMO_TASK_MIGRATION_DISABLED_OFFSET) ||
        *(const volatile int32_t *)((const char *)task + NEMO_TASK_NR_CPUS_ALLOWED_OFFSET) == 1)
        return nemo_cpu_in(__cpu_online_mask, core);
    return !nemo_cpu_in(__cpu_dying_mask, core) && nemo_cpu_in(__cpu_online_mask, core);
}

// The cores nemo_task_allowed_on allows, at once, into the first `words`
// words of `out`: the task's mask over the cores up and active is all of
// them in the usual case, and only a core up but not active needs the kernel
// thread rules.
static void nemo_task_allowed_cores(const void *task, unsigned long *out, unsigned int words) {
    const unsigned long *mask =
        *(const unsigned long *const *)((const char *)task + NEMO_TASK_CPUS_PTR_OFFSET);
    unsigned int end = nemo_cores_end();
    for (unsigned int w = 0; w < words; ++w) {
        unsigned long up = 0;
        for (unsigned int c = w * 64u; c < end && c < w * 64u + 64u; ++c)
            if (nemo_core_is_up((int)c)) up |= 1UL << (c % 64);
        unsigned long want = mask ? mask[w] & up : 0;
        unsigned long active = __atomic_load_n(&__cpu_active_mask[w], __ATOMIC_RELAXED);
        unsigned long cores = want & active;
        for (unsigned long rest = want & ~active; rest; rest &= rest - 1)
            if (nemo_task_allowed_on(task, w * 64u + (unsigned int)__builtin_ctzl(rest)))
                cores |= rest & -rest;
        __atomic_store_n(&out[w], cores, __ATOMIC_RELAXED);
    }
}

// select_fallback_rq's last resort, for a task no core may run: this core,
// unless it is going down (still a Linux CPU, no longer active), then an
// active one. A core that is not yet a Linux CPU runs what it is handed: its
// own bring-up, as its idle task. Linux also widens the task's cpumask there
// (do_set_cpus_allowed, under p->pi_lock); this port's try_to_wake_up takes
// no pi_lock, so the task keeps its mask and runs where it can.
static unsigned int nemo_fallback_core(unsigned int here) {
    if (!nemo_core_is_up((int)here) || nemo_cpu_in(__cpu_active_mask, here))
        return here;
    for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c)
        if (nemo_core_is_up((int)c) && nemo_cpu_in(__cpu_active_mask, c))
            return c;
    return here;
}

//===----------------------------------------------------------------------===//
// Bringing a CPU up (hardware entry). Linux's smp_init runs as
// written; its cpu_boot (PSCI CPU_ON) is replaced: the core already runs the
// event loop, so it is handed a frame that does head.S's part and runs
// secondary_start_kernel, which ends in cpu_startup_entry and so returns the
// core to the event loop. A core runs no Linux code before this.
//===----------------------------------------------------------------------===//
struct nemo_secondary_data { void *task; long status; };
extern struct nemo_secondary_data secondary_data;
extern unsigned long __per_cpu_offset[];
extern void secondary_start_kernel(struct TaskFrame *frame);
extern char init_task;

int nemo_core_is_up(int core) {
    struct nemo_core *c = core >= 0 ? nemo_core_of((unsigned int)core) : NULL;
    return c && __atomic_load_n(&c->up, __ATOMIC_ACQUIRE);
}

// The task a core runs as when it runs no task: its idle task.
void *nemo_core_idle(unsigned int core) {
    struct nemo_core *c = nemo_core_of(core);
    void *idle = c ? c->idle_task : NULL;
    return idle ? idle : &init_task;
}

// sp_el0 is the idle task already, which the dispatcher installed as this
// frame's task, and TPIDR_EL1 this CPU's per-CPU offset (boot.S).
static void nemo_secondary_entry(struct TaskFrame *frame) {
    unsigned int cpu = *(uint32_t *)((char *)frame + 48);
    nemo_core_of(cpu)->idle_task = frame->virtual_task_struct;
    __atomic_store_n(&nemo_core_of(cpu)->started, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&nemo_core_of(cpu)->up, 1, __ATOMIC_RELEASE);
    frame->handler = (void (*)(void *))secondary_start_kernel;
    frame->state = 0;
    __attribute__((musttail)) return nemo_trampoline(frame);
}

// cpu_psci_cpu_boot(cpu) -> int, split out of Linux by NemoCPSPass: PSCI
// CPU_ON, as Linux's own does, with nemoOS's entry in place of head.S's.
extern uint64_t __cpu_logical_map[];
extern uint32_t psci_conduit;          /* enum arm_smccc_conduit: 1 SMC, 2 HVC */
extern char nemo_secondary_boot[];

// PSCI CPU_ON (64-bit, 0xC4000003), its result mapped as psci_to_linux_errno
// maps it: NOT_SUPPORTED -EOPNOTSUPP, DENIED -EPERM, anything else -EINVAL.
static int64_t nemo_psci_cpu_on(uint64_t mpidr, uint64_t entry) {
    register uint64_t x0 __asm__("x0") = 0xC4000003ULL;
    register uint64_t x1 __asm__("x1") = mpidr;
    register uint64_t x2 __asm__("x2") = entry;
    register uint64_t x3 __asm__("x3") = 0;
    if (psci_conduit == 1)
        __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3)
                         : "memory");
    else
        __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3)
                         : "memory");
    switch ((int64_t)x0) {
    case 0:  return 0;
    case -1: return -95;
    case -3: return -1;
    default: return -22;
    }
}

// Taking a CPU down and up again (hardware entry). Linux's cpu_down
// runs as written; the dying CPU's idle loop then owes cpuhp_report_idle_dead
// and arch_cpu_idle_dead. nemoOS's idle is the event loop: the core reports
// itself dead -- also to cpuhp_bp_sync_dead, as arm64's cpu_die does -- and
// parks there, masked, taking no Linux work. cpu_kill finds it parked; the
// next cpu_boot hands it its entry again rather than CPU_ON. Powering it off
// would not work: under HVF, PSCI CPU_OFF returns, and cpu_die then BUG()s.
extern void cpuhp_report_idle_dead(struct TaskFrame *frame);
extern void cpuhp_ap_report_dead(struct TaskFrame *frame);
static void nemo_cpu_dead(unsigned int c) {
    __asm__ volatile("msr daifset, #3" ::: "memory");
    nemo_run_as_idle(cpuhp_report_idle_dead, c);
    nemo_run_as_idle(cpuhp_ap_report_dead, c);
    nemo_core_of(c)->idle_ready = 0;
    __atomic_store_n(&nemo_core_of(c)->up, 0, __ATOMIC_RELEASE);
    nemo_runq_drain(c);
    __atomic_store_n(&nemo_core_of(c)->parked, 1, __ATOMIC_RELEASE);
    send_event_multicore();
}

// The event loop of a core that is not a Linux CPU: it waits, unless
// cpu_boot asked it to come up again.
void nemo_core_down_wait(int core) {
    unsigned int c = (unsigned int)core;
    if (__atomic_exchange_n(&nemo_core_of(c)->boot_req, 0u, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&nemo_core_of(c)->parked, 0, __ATOMIC_RELEASE);
        nemo_secondary_linux_start(core);
        return;
    }
    __asm__ volatile("msr daifset, #3\n\twfe" ::: "memory");
}

// The spin-table enable method: each CPU waits in its
// firmware's loop until a nonzero address appears at its cpu-release-addr.
// Linux releases it into head.S's holding pen, not in this image; here prepare
// does nothing, and boot releases the core to nemo_secondary_boot when
// __cpu_up asks, as cpu_psci_cpu_boot's CPU_ON does. A spin-table CPU cannot
// be taken down (no cpu_die), so a core is released once. Both split out of
// Linux by NemoCPSPass; the release address is in RAM, in the linear map.
extern uint64_t cpu_release_addr[];
extern int64_t memstart_addr;
extern void dcache_clean_inval_poc(unsigned long start, unsigned long end);
#define NEMO_PAGE_OFFSET 0xFFFFFF8000000000UL       /* VA_BITS 39 */
// The int a split-out function returns, to its caller.
static struct TaskFrame *nemo_return_int(struct TaskFrame *frame, int64_t result) {
    struct TaskFrame *parent = frame->parent_job;
    if (parent) parent->yield_val = result;
    slab_free_frame(frame);
    return parent;
}

// -ENODEV (-19) for a CPU with no release address.
void smp_spin_table_cpu_prepare(struct TaskFrame *frame) {
    unsigned int cpu = *(uint32_t *)((char *)frame + 48);
    struct TaskFrame *parent = nemo_return_int(
        frame, cpu < NEMO_NR_CPUS && cpu_release_addr[cpu] ? 0 : -19);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline(parent);
    }
}

void smp_spin_table_cpu_boot(struct TaskFrame *frame) {
    unsigned int cpu = *(uint32_t *)((char *)frame + 48);
    int64_t result = -19;
    if (cpu < NEMO_NR_CPUS && cpu != 0 && cpu_release_addr[cpu] && nemo_core_prepare(cpu)) {
        extern uint64_t kimage_voffset;
        volatile uint64_t *release = (volatile uint64_t *)
            (NEMO_PAGE_OFFSET + (cpu_release_addr[cpu] - (uint64_t)memstart_addr));
        *release = (uint64_t)(uintptr_t)nemo_secondary_boot - kimage_voffset;
        dcache_clean_inval_poc((unsigned long)release, (unsigned long)(release + 1));
        __asm__ volatile("dsb sy\n\tsev" ::: "memory");
        result = 0;
    }
    struct TaskFrame *parent = nemo_return_int(frame, result);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline(parent);
    }
}

// cpu_psci_cpu_kill(cpu) -> int, split out of Linux by NemoCPSPass: 0 once
// the core is parked (cpuhp_report_idle_dead already ran on it).
void cpu_psci_cpu_kill(struct TaskFrame *frame) {
    unsigned int cpu = *(uint32_t *)((char *)frame + 48);
    int64_t result = -22;
    struct nemo_core *k = nemo_core_of(cpu);
    if (k) {
        while (!__atomic_load_n(&k->parked, __ATOMIC_ACQUIRE))
            __asm__ volatile("wfe");
        result = 0;
    }
    struct TaskFrame *parent = frame->parent_job;
    if (parent) parent->yield_val = result;
    slab_free_frame(frame);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline(parent);
    }
}

// nemo_vbar_el1_write(v), where Linux's C writes VBAR_EL1 (NemoCPSPass
// routeVbarWrites): v is one of Linux's Spectre-BHB tables, the three 2 KB
// slots of __bp_harden_el1_vectors, and nemoOS installs its own table for the
// same slot (tools/linux-shim/nemo-vectors.S). Any other table has no
// counterpart here, and installing it would leave nemoOS's entry: the core
// keeps its vectors and says so.
extern char __bp_harden_el1_vectors[], nemo_bhb_vectors[];
void nemo_vbar_el1_write(struct TaskFrame *frame) {
    uint64_t v = *(uint64_t *)((char *)frame + 48);
    uint64_t slot = v - (uint64_t)(uintptr_t)__bp_harden_el1_vectors;
    if (slot < 3 * 2048) {
        __asm__ volatile("msr vbar_el1, %0\n\tisb"
                         :: "r"((uint64_t)(uintptr_t)nemo_bhb_vectors + slot)
                         : "memory");
    } else {
        _printk_sync("[NEMO-FATAL] CPU%u: VBAR_EL1 %lx is not a table nemoOS has\n",
                     get_core_id(), (unsigned long)v);
    }
    struct TaskFrame *parent = frame->parent_job;
    slab_free_frame(frame);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline(parent);
    }
}

// A parked core is asked to come up again in its event loop; the boot CPU
// too, which Linux takes down like any other. A new one gets CPU_ON with the
// entry's load address, since it starts with the MMU off, as Linux's
// cpu_psci_cpu_boot passes __pa_symbol(secondary_entry).
void cpu_psci_cpu_boot(struct TaskFrame *frame) {
    unsigned int cpu = *(uint32_t *)((char *)frame + 48);
    int64_t result = -22;
    struct nemo_core *k = nemo_core_of(cpu);
    if (k && __atomic_load_n(&k->started, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&k->boot_req, 1, __ATOMIC_RELEASE);
        send_event_multicore();
        result = 0;
    } else if (nemo_core_prepare(cpu)) {
        extern uint64_t kimage_voffset;
        result = nemo_psci_cpu_on(__cpu_logical_map[cpu],
                                  (uint64_t)(uintptr_t)nemo_secondary_boot -
                                      kimage_voffset);
        if (result)
            _printk_sync("[NEMO-BOOT] CPU%u: PSCI CPU_ON failed (%ld)\n",
                         cpu, (long)result);
    }
    struct TaskFrame *parent = frame->parent_job;
    if (parent) parent->yield_val = result;
    slab_free_frame(frame);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline(parent);
    }
}

// Called by main on a secondary core before its event loop: head.S's
// __secondary_switched -- the idle task __cpu_up published, then
// secondary_start_kernel, which returns here through cpu_startup_entry.
void nemo_secondary_linux_start(int core) {
    void *idle = secondary_data.task;
    if (!idle) {
        _printk_sync("[NEMO-FATAL] core %d started with no idle task\n", core);
        for (;;) __asm__ volatile("wfe");
    }
    struct TaskFrame *entry = slab_alloc_frame(nemo_cps_frame_bytes(
        (const void *)secondary_start_kernel, 256));
    if (!entry) {
        _printk_sync("[NEMO-FATAL] no frame to start CPU %d\n", core);
        for (;;) __asm__ volatile("wfe");
    }
    entry->handler = (void (*)(void *))nemo_secondary_entry;
    entry->parent_job = NULL;
    entry->state = 0;
    entry->virtual_task_struct = idle;
    entry->on_stack = 0;
    entry->yield_val = 0;
    *(uint32_t *)((char *)entry + 48) =
        *(const uint32_t *)((char *)idle + NEMO_TASK_TI_CPU_OFFSET);
    nemo_dispatch_cps_frame(entry);
}

// A preemption request, as the tick and wake-up paths make one in Linux
// (resched_curr): a task that an interrupt finds running while other work
// waits for a CPU is marked TIF_NEED_RESCHED, so the next scheduling point
// it reaches -- cond_resched(), an optimistic lock spin, the return to user
// space -- gives the core up. Without it nothing ever asked a running task to
// yield: four CPUs spun in rwsem_optimistic_spin on a lock whose handoff
// waiter had been woken and was waiting in a queue for a CPU (msgstress01).
static bool nemo_work_waiting(void) {
    for (unsigned int c = 0, end = nemo_cores_end(); c < end; ++c) {
        struct nemo_core *k = nemo_core_of(c);
        if (!k) continue;
        if (__atomic_load_n(&k->queue.head, __ATOMIC_RELAXED) !=
            __atomic_load_n(&k->queue.tail, __ATOMIC_RELAXED))
            return true;
        if (nemo_inbox_pending(c)) return true;
    }
    return false;
}

// The tick's update_curr for a running fair task, which sits off Linux's tree
// (se.on_rq 0). Linux 7.x's task_tick_fair does nothing for an entity not
// on the run queue, so nothing advanced the running task's vruntime and
// nemo_runq_owes never found a queued task behind it. The run-queue lock is
// taken without the preempt count: sp_el0 is the user's
// stack on an EL0 trap, so it does not name the task whose count that is. A
// contended lock leaves it to the next interrupt.
static void nemo_tick_account(unsigned int core, void *task) {
    char *rq = nemo_cpu_rq(core);
    if (NEMO_RQ_FIELD(rq, NEMO_RQ_CURR_OFFSET) != task || !nemo_acct_native(rq, task)) return;
    if (!nemo_rq_lock_word(rq)) return;
    nemo_acct_update_curr(rq, task);
    __atomic_store_n((uint8_t *)(rq + NEMO_RQ_LOCK_OFFSET), 0, __ATOMIC_RELEASE);
}

// A task this CPU may no longer run (it is going down) leaves it, as
// balance_push makes it leave.
void nemo_request_resched(void *task) {
    if (!task) return;
    if (*(const uint32_t *)((const char *)task + NEMO_TASK_FLAGS_OFFSET) &
        NEMO_PF_IDLE)
        return;
    unsigned int here = get_core_id();
    nemo_tick_account(here, task);
    nemo_runq_balance(here);
    if (!nemo_work_waiting() && !nemo_runq_owes(here, task) &&
        nemo_task_allowed_on(task, here))
        return;
    nemo_resched_task(task);
}

// Called by the event-loop bridge (boot.S nemo_dispatch_cps_frame) in place of
// nemo_trampoline. A task's continuation starts with interrupts enabled, as a
// task runs after finish_task_switch: the EL0 entry and Linux's way back to
// user space mask them, and the port returns to the event loop without an
// eret, so cores ran on masked -- no tick, no preemption request, no timers.
// Not before Linux has enabled interrupts at boot, nor on a core not brought up.
extern bool early_boot_irqs_disabled;

// A frame whose task may not run here goes to the inbox of a core it may, or
// an active one (nemo_fallback_core). A core starting a task's frames switches
// its run queue to that task here and nowhere else: switching
// inside a chain, which may hold a run-queue lock, made a core wait for a lock
// it held; task_cpu changes only by the switch-in's set_task_cpu.
void nemo_event_dispatch(struct TaskFrame *frame) {
    void *task = frame ? frame->virtual_task_struct : NULL;
    unsigned int core = get_core_id();
    nemo_core_of(core)->perf.dispatch++;
    if (!early_boot_irqs_disabled && nemo_core_is_up((int)core))
        __asm__ volatile("msr daifclr, #3" ::: "memory");
    if (task && !nemo_task_allowed_on(task, core)) {
        unsigned int to = *(const uint32_t *)((char *)task +
                                              NEMO_TASK_TI_CPU_OFFSET);
        unsigned int end = nemo_cores_end();
        if (!nemo_task_allowed_on(task, to)) {
            for (to = 0; to < end; ++to)
                if (nemo_task_allowed_on(task, to)) break;
        }
        if (to < end) {
            nemo_affinity_forwarded++;
            nemo_inbox_push(to, frame);
            return;
        }
        to = nemo_fallback_core(core);
        if (to != core) {
            nemo_affinity_forwarded++;
            nemo_inbox_push(to, frame);
            return;
        }
    }
    if (task && nemo_core_is_up((int)core) &&
        NEMO_RQ_FIELD(nemo_cpu_rq(core), NEMO_RQ_CURR_OFFSET) != task &&
        nemo_rq_tracks(core, task)) {
        nemo_rqop_start(NEMO_RQ_SWITCH_IN, task, NULL, frame, 0, 0);
        return;
    }
    nemo_trampoline(frame);
}

// A block of `order` from the buddy lists: an exact fit first, then the
// smallest larger block split, or a merged heap is one big block nobody can
// take a page from. Zeroed, since nemo_dynamic_alloc hands out zeroed memory
// and callers rely on it.
static unsigned long nemo_take_pages_from_list(unsigned int order) {
    if (order >= NEMO_PAGE_ORDER_MAX) return 0UL;
    unsigned int from = order;
    while (from < NEMO_PAGE_ORDER_MAX && !nemo_page_free_list[from]) from++;
    if (from < NEMO_PAGE_ORDER_MAX) {
        unsigned long block = (unsigned long)nemo_page_free_list[from];
        nemo_page_list_remove(block, from);
        while (from > order) {
            from--;
            nemo_page_list_insert(block + (4096UL << from), from);
            nemo_page_splits++;
        }
        void *reused = (void *)block;
        nemo_page_reused_count++;
        uint64_t *z = (uint64_t *)reused;
        unsigned long words = ((1UL << order) * 4096UL) / 8UL;
        for (unsigned long i = 0; i < words; ++i) z[i] = 0;
        return (unsigned long)reused;
    }
    return 0UL;
}

// A task's CFS bandwidth throttle is the event loop's, at its return to EL0.
// 7.x's set_next_task_fair arms throttle_cfs_rq_work for a task whose
// cfs_rq is out of runtime, from the switch and from sched_move_task alike,
// and that work dequeues a task the event loop never queued. task_throttle_setup_work
// adds nothing for a task that already has the work, so the task starts so.
static inline void nemo_throttle_is_ours(void *task) {
    *(void *volatile *)((char *)task + NEMO_TASK_SCHED_THROTTLE_WORK_OFFSET) = NULL;
}

// wake_up_new_task: the child is runnable when its first frame is queued; every
// task copy_process makes starts in ret_from_fork (el0.c). A task with no mm
// of its own gets no active_mm from copy_mm, and Linux lends the previous
// task's at the first switch-in (mmgrab_lazy_tlb); the port's tasks switch
// from no previous one, so they borrow init_mm with the reference Linux takes,
// released by exec_mmap's mmdrop_lazy_tlb. Then activate_task on its run
// queue, as Linux's does, before it first runs.
void wake_up_new_task(struct TaskFrame *frame) {
    extern void nemo_el0_start_child(void *task);
    void *task = *(void **)((char *)frame + 48);
    *(volatile uint32_t *)((char *)task + NEMO_TASK_STATE_OFFSET) = 0u;
    nemo_throttle_is_ours(task);
    void **active_mm = (void **)((char *)task + NEMO_TASK_ACTIVE_MM_OFFSET);
    if (!*(void **)((char *)task + NEMO_TASK_MM_OFFSET) && !*active_mm) {
        extern char init_mm[];
        __atomic_add_fetch((int32_t *)(init_mm + NEMO_MM_COUNT_OFFSET), 1,
                           __ATOMIC_RELAXED);
        *active_mm = init_mm;
    }
    struct TaskFrame *parent = frame->parent_job;
    slab_free_frame(frame);
    if (nemo_rq_tracks(get_core_id(), task)) {
        nemo_rqop_start(NEMO_RQ_NEW, task, parent, NULL, 0, 0);
        return;
    }
    nemo_el0_start_child(task);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline(parent);
    }
}

// What finish_task_switch does for a task that has just died, which the
// port's scheduler owes Linux because it replaces the switch:
// drop the reference on the task's stack and the scheduler's rcu_users
// reference. Without the second, rcu_users never reaches zero,
// delayed_put_task_struct never runs, and no task_struct was ever freed.
// Linux's own functions do the work; NemoCPSPass exports them by name.
extern char init_task;
extern void put_task_stack(struct TaskFrame *frame);
extern void put_task_struct_rcu_user(struct TaskFrame *frame);

static void nemo_dead_task_step(struct TaskFrame *frame);

static void nemo_dead_task_call(struct TaskFrame *self, void *task,
                                void (*fn)(struct TaskFrame *)) {
    struct TaskFrame *child = nemo_call_frame(
        (const void *)fn, nemo_cps_frame_bytes((const void *)fn, 256), self,
        self->virtual_task_struct);
    if (!child) {
        _printk_sync("[NEMO-FATAL] dead-task release: no frame for %p\n", task);
        slab_free_frame(self);
        return;
    }
    *(void **)((char *)child + 48) = task;
    nemo_trampoline(child);
}

// state 0: the lazy mm reference, falling through to 1 when none is dropped;
// 1: put_task_stack(task); 2: put_task_struct_rcu_user(task); 3: done. The
// task pointer is at +48. As finish_task_switch releases a dead prev's
// rq->prev_mm, a task with no mm of its own drops the lazy reference it holds
// on active_mm (exit_mm's mmgrab_lazy_tlb, or wake_up_new_task's lend). Each
// core holds its own reference on the mm in its TTBR0, so this cannot free
// page tables in use.
static void nemo_dead_task_step(struct TaskFrame *frame) {
    void *task = *(void **)((char *)frame + 48);
    switch (frame->state) {
    case 0: {
        frame->state = 1;
        void **active_mm = (void **)((char *)task + NEMO_TASK_ACTIVE_MM_OFFSET);
        void *mm = *active_mm;
        if (!*(void **)((char *)task + NEMO_TASK_MM_OFFSET) && mm) {
            *active_mm = NULL;
            if (__atomic_sub_fetch((int32_t *)((char *)mm + NEMO_MM_COUNT_OFFSET),
                                   1, __ATOMIC_ACQ_REL) == 0) {
                nemo_dead_task_call(frame, mm, __mmdrop);
                return;
            }
        }
    }
    case 1:
        frame->state = 2;
        nemo_dead_task_call(frame, task, put_task_stack);
        return;
    case 2:
        frame->state = 3;
        nemo_dead_task_call(frame, task, put_task_struct_rcu_user);
        return;
    default:
        slab_free_frame(frame);
        return;
    }
}

static void nemo_segments_release_task(void *task);
void nemo_el0_release_trap_segment(void *task);
// finish_task_switch runs as the next task on this CPU; with none, the CPU's
// idle task, which the release runs as.
static void nemo_finish_dead_task(void *task) {
    if (!task || task == (void *)&init_task)
        return;
    nemo_el0_release_trap_segment(task);
    nemo_segments_release_task(task);
    struct TaskFrame *f = slab_alloc_frame(256);
    if (!f) {
        _printk_sync("[NEMO-FATAL] dead-task release: no frame for %p\n", task);
        return;
    }
    f->handler = (void (*)(void *))nemo_dead_task_step;
    f->parent_job = NULL;
    f->state = 0;
    f->virtual_task_struct = nemo_core_idle(get_core_id());
    f->on_stack = 0;
    f->yield_val = 0;
    *(void **)((char *)f + 48) = task;
    nemo_dead_task_step(f);
}

// do_task_dead: Linux's sets TASK_DEAD and switches away for good; here the
// dying task's chain ends, and finish_task_switch's obligations for it are
// done here. TASK_DEAD and PF_NOFREEZE are set as Linux's set_special_state
// does, since the stack release and the final put check them. The task leaves
// its run queue and the CPU goes idle, as __schedule's block for TASK_DEAD does.
void do_task_dead(struct TaskFrame *frame) {
    void *task = frame->virtual_task_struct;
    *(volatile uint32_t *)((char *)task + NEMO_TASK_STATE_OFFSET) = NEMO_TASK_DEAD;
    *(volatile uint32_t *)((char *)task + NEMO_TASK_FLAGS_OFFSET) |= NEMO_PF_NOFREEZE;
    nemo_park_drop(task);
    while (frame) {
        struct TaskFrame *parent = nemo_frame_parent(frame);
        slab_free_frame(frame);
        frame = parent;
    }
    if (nemo_rq_tracks(get_core_id(), task)) {
        nemo_rqop_start(NEMO_RQ_DEAD, task, NULL, NULL, 1, 0);
        return;
    }
    nemo_finish_dead_task(task);
}

// Boot bridge: hand Linux the DTB pointer and queue start_kernel. Memory is
// the device tree's: setup_arch's early_init_dt_scan adds it on every board.
// sp_el0 is set to init_task so current works, and dummy_percpu_var is
// referenced so it is linked.
void nemo_start_kernel(void) {
    extern void *slab_alloc_frame(unsigned long size);
    uint64_t dtb_phys = scan_qemu_dtb();
    _printk("[NEMO-BOOT] Wire real DTB physical address %px to __fdt_pointer and start_kernel...\n", (void *)dtb_phys);
    __fdt_pointer = dtb_phys;

    _printk("[NEMO-BOOT] Initializing register sp_el0 with init_task address...\n");
    extern char init_task;
    asm volatile("msr sp_el0, %0" :: "r" (&init_task) : "memory");

    extern char dummy_percpu_var[];
    dummy_percpu_var[0] = 0;


    extern void enqueue_task_global(void *frame);
    extern char init_task;

    _printk("[NEMO-BOOT] Allocating TaskFrame for transformed start_kernel...\n");
    struct TaskFrame *frame = nemo_call_frame(
        (const void *)start_kernel,
        nemo_cps_frame_bytes((const void *)start_kernel, 256), NULL, &init_task);

    _printk("[NEMO-BOOT] Enqueuing transformed start_kernel through the CPS dispatcher...\n");
    enqueue_task_global(frame);
}

struct timespec64 {
    long long tv_sec;  /* seconds */
    long      tv_nsec; /* nanoseconds */
};

typedef uint64_t u64;

extern char init_task;
// The boot CPU's state: up from the start, running as init_task.
static struct nemo_core nemo_core0 = {
    .ctx = { .current = &init_task },
    .idle_window_ns = NEMO_IDLE_POLL_NS,
    .up = 1, .started = 1,
    .idle_task = &init_task,
};
// Every other CPU's: Linux gives each possible CPU its copy.
__attribute__((section(".data..percpu"))) struct nemo_core nemo_core_percpu;
// The template points at the boot CPU's, which keeps that value in its copy;
// nemo_core_prepare points every other CPU's copy at its own state.
__attribute__((section(".data..percpu"))) struct nemo_core *nemo_this_core_ptr = &nemo_core0;
struct nemo_core *nemo_cores[NEMO_NR_CPUS] = { &nemo_core0 };
volatile uint32_t nemo_core_limit = 1;

// A CPU's state, made ready by the CPU bringing it up, before it starts
// (cpu_boot): its per-CPU copy, published in nemo_cores, with the stack its
// entry (boot.S) takes. Kept when the CPU goes down, as Linux keeps its own.
struct nemo_core *nemo_core_prepare(unsigned int cpu) {
    struct nemo_core *c = nemo_core_of(cpu);
    if (c || cpu >= NEMO_NR_CPUS) return c;
    uintptr_t off = __per_cpu_offset[cpu];
    c = (struct nemo_core *)((uintptr_t)&nemo_core_percpu + off);
    c->cpu = cpu;
    c->ctx.current = &init_task;
    c->ctx.stack_top = c->stack + sizeof(c->stack);
    c->idle_window_ns = NEMO_IDLE_POLL_NS;
    *(struct nemo_core **)((uintptr_t)&nemo_this_core_ptr + off) = c;
    __atomic_store_n(&nemo_cores[cpu], c, __ATOMIC_RELEASE);
    uint32_t end = __atomic_load_n(&nemo_core_limit, __ATOMIC_RELAXED);
    while (end < cpu + 1u &&
           !__atomic_compare_exchange_n(&nemo_core_limit, &end, cpu + 1u, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        ;
    return c;
}

// The event loop's rings, for Kernel.swift: pool NULL for a CPU never brought up.
struct nemo_ring get_core_ring(int core) {
    struct nemo_core *c = core >= 0 ? nemo_core_of((unsigned int)core) : NULL;
    if (!c) return (struct nemo_ring){ NULL, NULL, NULL };
    return (struct nemo_ring){ c->event_pool, &c->queue.head, &c->queue.tail };
}
int get_max_cores(void) {
    return (int)nemo_cores_end();
}

void* nemo_get_current_ctx(void) {
    uint32_t core_id = get_core_id();
    void *ctx = nemo_core_of(core_id)->ctx.current;
    if (ctx == NULL) {
        return &init_task;
    }
    return ctx;
}

void set_core_current_ctx(uint32_t core_id, void* ctx) {
    if (!nemo_core_of(core_id)) {
        _printk_sync(
            "[NEMO-FATAL] invalid core context index %u; using hardware core\n",
            core_id);
        core_id = get_core_id();
    }
    nemo_set_current(core_id, ctx ? ctx : nemo_core_idle(core_id));
}

//===----------------------------------------------------------------------===//
// Direct Pass-Through Overrides for GIC/MMIO memory mappings (1:1 Identity Maps)
//===----------------------------------------------------------------------===//

typedef struct {
    unsigned long pgprot;
} pgprot_t_val_type;

//===----------------------------------------------------------------------===//
// Fundamental Root-Cause GIC Interrupt Dispatcher
//===----------------------------------------------------------------------===//

struct pt_regs;
extern void (*handle_arch_irq)(struct pt_regs *);
extern void irq_enter(struct TaskFrame *frame);
extern void irq_exit(struct TaskFrame *frame);
extern struct pt_regs *__irq_regs;

struct pt_regs *set_irq_regs(struct pt_regs *new_regs) {
    unsigned long offset = nemo_my_cpu_offset();
    struct pt_regs **ptr = (struct pt_regs **)(offset + (unsigned long)&__irq_regs);
    struct pt_regs *old_regs = *ptr;
    *ptr = new_regs;
    return old_regs;
}

// Linux's call_on_irq_stack switches to the IRQ stack and calls func(regs).
// There are no stacks here, so the adapter runs func as a CPS child instead;
// NemoCPSPass routes Linux's calls here (getNativeBoundaryAdapter).
void nemo_cps_call_on_irq_stack(struct TaskFrame *frame)
{
    if (frame->state == 0) {
        struct pt_regs *regs =
            *(struct pt_regs **)((char *)frame + 48);
        void (*handler)(struct TaskFrame *) =
            *(void (**)(struct TaskFrame *))((char *)frame + 56);
        struct TaskFrame *child = nemo_call_frame_below(
            frame, (const void *)handler, nemo_cps_frame_bytes((const void *)handler, 256),
            frame);
        if (!child) {
            _printk_sync("[NEMO-FATAL] call_on_irq_stack: failed to allocate callback frame\n");
            return;
        }

        frame->state = 1;
        *(struct pt_regs **)((char *)child + 48) = regs;
        __attribute__((musttail)) return nemo_trampoline(child);
    }

    struct TaskFrame *parent = frame->parent_job;
    slab_free_frame(frame);
    if (parent) {
        __attribute__((musttail)) return nemo_trampoline(parent);
    }
}

// irq_enter, the arch handler and irq_exit, in that order and not before. All
// three can yield, so as independent frames the next started while one was
// suspended: irq_exit could drain softirqs before the handler raised them, and
// set_irq_regs(old_regs) restore the per-CPU pointer while the handler still
// read it. Chained through parent_job, each step's completion comes back here
// and the next one starts.
struct nemo_irq_seq {
    struct TaskFrame header;
    struct pt_regs *regs;       /* +48, the argument handle_arch_irq reads */
    struct pt_regs *old_regs;   /* +56 */
    // The stack segment the sequence and its chain run in, or -1: the slab.
    int64_t segment;
    // The interrupted registers, copied: a suspended sequence outlives the vector's stack.
    uint64_t saved[NEMO_PT_REGS_SIZE / 8] __attribute__((aligned(16)));
};

// An interrupt's chain runs in a stack segment, the sequence at its top and
// each step's frames pushed under it, as a syscall's run on its task's
// stack: from the slab, every call in the handler, the hrtimer expiry and
// the wake-up it makes took a heap frame. The segment has no owning task;
// the sequence gives it back when it completes, on whichever core.
static struct nemo_irq_seq *nemo_irq_seq_alloc(void) {
    int i = nemo_segment_take(NULL, false);
    if (i < 0) {
        struct nemo_irq_seq *s = slab_alloc_frame(sizeof(struct nemo_irq_seq));
        if (s) s->segment = -1;
        return s;
    }
    struct nemo_irq_seq *s = (struct nemo_irq_seq *)
        ((uintptr_t)(nemo_segment_pool[i] + NEMO_THREAD_SIZE - sizeof(struct nemo_irq_seq)) &
         ~(uintptr_t)15);
    s->segment = i;
    return s;
}

static void nemo_irq_seq_free(struct nemo_irq_seq *s) {
    if (s->segment >= 0) nemo_segment_put((unsigned int)s->segment);
    else slab_free_frame(s);
}

// Whether `t` runs in the root task group and the root cgroup with no
// bandwidth on its run queue: its class's update_curr then reaches no group
// entity, throttle or cgroup that a task being moved or removed changes.
static bool nemo_in_root_group(char *rq, void *t) {
    char *cfs = rq + NEMO_RQ_CFS_OFFSET;
    char *cset = NEMO_PTR(t, NEMO_TASK_CGROUPS_OFFSET);
    return NEMO_PTR(NEMO_SE(t), NEMO_SE_CFS_RQ_OFFSET) == cfs &&
           !*(volatile int32_t *)(cfs + NEMO_CFS_RQ_RUNTIME_ENABLED_OFFSET) &&
           cset && !NEMO_PTR(NEMO_PTR(cset, NEMO_CSS_SET_DFL_CGRP_OFFSET),
                             NEMO_CGROUP_SELF_PARENT_OFFSET);
}

// Whether the interrupt's last step is a TICK op for the interrupted task: a
// running fair task in the root group that the switch's native accounting does
// not cover (a fair server running, an entity queued in Linux's tree). 7.x's
// task_tick_fair skips an entity off the run queue, so without the op nothing
// advances sum_exec_runtime and a CPU timer never fires; 6.18's accounts it
// either way. The class's update_curr leaves the vruntime alone there: it reads
// the entity's h_load, which nothing sets for a task that is never queued.
static bool nemo_tick_needs_class_account(void *task) {
#ifndef NEMO_CFS_RQ_H_CURR_OFFSET
    (void)task;
    return false;
#else
    if (!task || task == (void *)&init_task) return false;
    if (NEMO_TASK_U32(task, NEMO_TASK_FLAGS_OFFSET) & NEMO_PF_IDLE) return false;
    if (NEMO_PTR(task, NEMO_TASK_SCHED_CLASS_OFFSET) != fair_sched_class) return false;
    char *rq = nemo_cpu_rq(get_core_id());
    return NEMO_RQ_FIELD(rq, NEMO_RQ_CURR_OFFSET) == task && nemo_in_root_group(rq, task) &&
           !nemo_acct_native(rq, task);
#endif
}

// An EL0 interrupt's return, with `frame` its continuation: the TICK op first
// when the interrupted task needs it, resuming `frame` when it ends.
bool nemo_el0_tick_account(struct TaskFrame *frame) {
    void *task = frame->virtual_task_struct;
    if (!nemo_tick_needs_class_account(task)) return false;
    nemo_rqop_start(NEMO_RQ_TICK, task, frame, NULL, 0, 0);
    return true;
}

// The sequence's steps. A step with no frame falls through to the restore
// rather than leak the sequence; set_irq_regs(old_regs) comes after the
// handler has read the registers; and the period timer, or its CSD to this
// CPU, may have unthrottled a group, so the limbo is polled. A step is
// entered directly: the sequence runs as the task it interrupted, installed.
static void nemo_irq_sequence(struct TaskFrame *frame) {
    struct nemo_irq_seq *f = (struct nemo_irq_seq *)frame;
    void (*step)(struct TaskFrame *) = NULL;
    bool pass_regs = false;

    switch (frame->state) {
    case 0: step = irq_enter; break;
    case 1:
        if (handle_arch_irq) {
            step = (void (*)(struct TaskFrame *))handle_arch_irq;
            pass_regs = true;
        }
        break;
    case 2: step = irq_exit; break;
    case 3:
        if (nemo_tick_needs_class_account(frame->virtual_task_struct)) {
            frame->state = 4;
            nemo_rqop_start(NEMO_RQ_TICK, frame->virtual_task_struct, frame, NULL, 0, 0);
            return;
        }
        break;
    default: break;
    }

    if (frame->state <= 3) {
        frame->state++;
        if (!step) {
            __attribute__((musttail)) return nemo_irq_sequence(frame);
        }
        struct TaskFrame *child = nemo_call_frame_below(
            frame, (const void *)step, nemo_cps_frame_bytes((const void *)step, 256),
            frame);
        if (!child) {
            _printk_sync("[NEMO-FATAL] dispatch_gic_irq: failed to allocate "
                         "CPS frame\n");
            frame->state = 4;
            __attribute__((musttail)) return nemo_irq_sequence(frame);
        }
        if (pass_regs) *(struct pt_regs **)((char *)child + 48) = f->regs;
        __attribute__((musttail)) return nemo_trampoline_direct(child);
    }

    set_irq_regs(f->old_regs);
    nemo_this_core()->perf.irq_completed++;
    nemo_irq_seq_free(f);
    nemo_limbo_poll();
}

static void nemo_frame_cache_restart(void *regs);

// A core's event ring at its deepest, sampled at each interrupt and reported
// as the frame heap is.
static int32_t nemo_q_depth_reported = 16;
static void nemo_q_depth_note(int cid, int32_t depth) {
    nemo_q_depth_max[cid] = depth;
    if (depth < __atomic_load_n(&nemo_q_depth_reported, __ATOMIC_RELAXED)) return;
    __atomic_store_n(&nemo_q_depth_reported, depth * 2, __ATOMIC_RELAXED);
    _printk_sync("[NEMO-ARENA] event ring: %d deep of %d (core %d)\n", depth,
                 (int)get_core_event_pool_size(), cid);
}

// An interrupt from the vector: restart any interrupted frame-cache sequence,
// then run irq_enter, the handler and irq_exit as one chain in a stack segment,
// as the interrupted task, as Linux does; the registers are copied, since a
// suspended chain outlives the vector's stack. Linux's EL1 entry and exit leave
// current alone, so this core's current, installed and TLS are put back after.
// Each interrupt samples the event ring's depth from head and tail (its count
// is never written) and backlog, and rarely a spin.
void dispatch_gic_irq(struct pt_regs *regs) {
    extern char init_task;
    if (regs) nemo_frame_cache_restart(regs);
    struct nemo_irq_seq *seq = nemo_irq_seq_alloc();
    if (!seq) {
        _printk_sync("[NEMO-FATAL] dispatch_gic_irq: failed to allocate "
                     "sequence frame\n");
        return;
    }
    nemo_this_core()->perf.irq_chains++;
    if (nemo_lazy_dropped && nemo_ring_pos > 29000UL &&
        nemo_spin_samples < 8UL && regs) {
        nemo_spin_samples++;
        const uint64_t *r = (const uint64_t *)regs;
        _printk_sync("[NEMO-LAZY] spin #%lu core=%d pc=%p lr=%p pstate=%p "
                     "x0=%p x1=%p x2=%p x3=%p irqs=%lu\n",
                     nemo_spin_samples, (int)get_core_id(),
                     (void *)r[32], (void *)r[30], (void *)r[33],
                     (void *)r[0], (void *)r[1], (void *)r[2], (void *)r[3],
                     nemo_perf_sum_irq_chains());
        _printk_sync("[NEMO-LAZY]     chains=%lu completed=%lu outstanding=%lu "
                     "pcpu_lock=%u\n",
                     nemo_perf_sum_irq_chains(), nemo_perf_sum_irq_completed(),
                     nemo_perf_sum_irq_chains() - nemo_perf_sum_irq_completed(),
                     nemo_pcpu_lock);
    }
    {
        int cid = (int)get_core_id();
        if (cid >= 0 && cid < 8) {
            int32_t cap = (int32_t)get_core_event_pool_size();
            int32_t hd = nemo_core_of((unsigned int)cid)->queue.head;
            int32_t tl = nemo_core_of((unsigned int)cid)->queue.tail;
            int32_t depth = (cap > 0) ? ((tl - hd + cap) % cap) : 0;
            if (depth > nemo_q_depth_max[cid]) nemo_q_depth_note(cid, depth);
            if (depth > 0) {
                unsigned long run = ++nemo_q_backlog[cid];
                if (run > nemo_q_backlog_max[cid]) nemo_q_backlog_max[cid] = run;
            } else {
                nemo_q_backlog[cid] = 0;
            }
        }
    }
    seq->header.handler = (void (*)(void *))nemo_irq_sequence;
    seq->header.parent_job = NULL;
    seq->header.state = 0;
    seq->header.virtual_task_struct =
        nemo_this_core()->ctx.current;
    seq->header.on_stack = seq->segment >= 0;
    seq->header.yield_val = 0;
    if (regs) __builtin_memcpy(seq->saved, regs, NEMO_PT_REGS_SIZE);
    seq->regs = regs ? (struct pt_regs *)seq->saved : NULL;
    seq->old_regs = set_irq_regs(seq->regs);
    unsigned long before = nemo_this_core()->perf.irq_completed;
    unsigned int core = get_core_id();
    void *interrupted = nemo_core_of(core)->ctx.current;
    void *installed = nemo_core_of(core)->ctx.installed;
    uint64_t tls;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tls));
    nemo_cps_call(nemo_trampoline, &seq->header);
    if (nemo_this_core()->perf.irq_completed == before) nemo_irq_suspended++;
    nemo_set_current(core, interrupted);
    nemo_request_resched(interrupted);
    if (nemo_core_of(core)->ctx.installed != installed) {
        nemo_core_of(core)->ctx.installed = installed;
        __asm__ volatile("msr tpidr_el0, %0" :: "r"(tls) : "memory");
    }
}

/* === Dummy Placeholder Buffers to Prevent NULL Pointer Dereference on Legacy Boot Init === */
// init_task's stack, as Linux's own: THREAD_SIZE bytes, aligned to it. A
// frame is on a task's stack when it lies within THREAD_SIZE of task->stack,
// so a shorter placeholder would count whatever follows
// it -- Support's .bss -- as init_task's stack.
unsigned long init_stack[NEMO_THREAD_SIZE / sizeof(unsigned long)]
    __attribute__((aligned(NEMO_THREAD_SIZE)));
unsigned long early_init_stack[8];
