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

// The EL0 boundary (hardware entry). nemoOS replaces only
// what entry.S does in assembly: saving the user registers on the way in and
// the eret on the way out. Between is Linux's own CPS-transformed C, and user
// state lives where Linux keeps it. Written in C, not Swift: a Swift function
// reference can be a thunk, and nemo_cps_frame_bytes reads a handler's frame
// size from before its entry, so a wrong handler address is an undersized
// frame.

#include "Support.h"
#include "nemo_core.h"
#include "generated/nemo_linux_offsets.h"

extern void el0t_64_sync_handler(struct TaskFrame *frame);
extern void el0t_64_irq_handler(struct TaskFrame *frame);
extern void jump_to_el0_regs(const void *regs, const void *fpsimd, uint64_t tls);
extern void __task_pid_nr_ns(struct TaskFrame *frame);
extern void calculate_sigpending(struct TaskFrame *frame);
extern void nemo_cps_arch_copy_to_user(struct TaskFrame *frame);
extern void asm_exit_to_user_mode(struct TaskFrame *frame);


#define NEMO_PSR_MODE_MASK     0x1fULL /* M[4:0]: 0 is EL0t, AArch64 */

static inline char *nemo_task_regs(void *task) {
    char *stack = *(char **)((char *)task + NEMO_TASK_STACK_OFFSET);
    return stack + NEMO_TASK_PT_REGS_OFFSET;
}

static inline char *nemo_task_fpsimd(void *task) {
    return (char *)task + NEMO_TASK_FPSIMD_OFFSET;
}

static __attribute__((noreturn)) void nemo_el0_fatal(const char *what,
                                                    void *task) {
    _printk_sync("[NEMO-FATAL] EL0 boundary: %s (task %p, core %u)\n", what,
                 task, get_core_id());
    for (;;) __asm__ volatile("wfe");
}

static struct TaskFrame *nemo_el0_frame(void (*handler)(struct TaskFrame *),
                                        void *task,
                                        struct TaskFrame *parent) {
    struct TaskFrame *f = nemo_call_frame(
        (const void *)handler, nemo_cps_frame_bytes((const void *)handler, 256),
        parent, task);
    if (!f) nemo_el0_fatal("no frame", task);
    return f;
}

// The first frame of a chain that starts with the task's kernel stack
// empty -- a trap from EL0, a new task's own function -- goes at the top of
// that stack, below pt_regs, and the chain's calls push below it.
// Nothing else of the task's is on its stack then: it was in user
// space, or it has not run yet. A kernel built without frame stacks enters
// it as any frame and frees nothing (slab_free_frame).
static struct TaskFrame *nemo_el0_stack_frame_sized(
        void (*handler)(struct TaskFrame *), void *task,
        struct TaskFrame *parent, unsigned long size) {
    uintptr_t top = (uintptr_t)nemo_task_regs(task);
    struct TaskFrame *f = (struct TaskFrame *)((top - size) & ~(uintptr_t)15);
    f->handler = (void (*)(void *))handler;
    f->parent_job = parent;
    f->state = 0;
    f->virtual_task_struct = task;
    f->on_stack = 1;
    f->yield_val = 0;
    return f;
}

static struct TaskFrame *nemo_el0_stack_frame(
        void (*handler)(struct TaskFrame *), void *task,
        struct TaskFrame *parent) {
    return nemo_el0_stack_frame_sized(
        handler, task, parent, nemo_cps_frame_bytes((const void *)handler, 256));
}

static void nemo_el0_return(struct TaskFrame *frame);

// The task an interrupt from EL0 interrupted, per core, until the return to EL0
// that follows has had its run-queue accounting (nemo_el0_tick_account).
static void *nemo_el0_irq_task[NEMO_NR_CPUS];

// The continuation under every EL0 handler. A throttled task waits for runtime
// rather than return, as 6.18's throttle_cfs_rq_work holds it.
// Reached inside the trap that started the chain, with FP state live in
// this CPU and nothing else to run here, it goes back from the trap itself, as
// ret_to_user does (boot.S .Lel0_eret_nofp), so nothing nests. Reached from the
// event loop's own dispatch it enters EL0 directly. Otherwise it goes through
// this core's queue, where nemo_leave_cpu saves the live FP state.
static void nemo_el0_resume(struct TaskFrame *frame) {
    void *task = frame->virtual_task_struct;
    unsigned long *ti_flags =
        (unsigned long *)((char *)task + NEMO_TASK_TI_FLAGS_OFFSET);
    extern bool nemo_task_throttled(void *task);
    extern void nemo_limbo_poll(void);
    extern void nemo_throttle_switch(struct TaskFrame *ret, void *regs);
    nemo_limbo_poll();
    if (nemo_task_throttled(task)) {
        frame->handler = (void (*)(void *))nemo_el0_resume;
        frame->state = 0;
        nemo_throttle_switch(frame, nemo_task_regs(task));
        return;
    }
    unsigned int core = get_core_id();
    if (nemo_el0_irq_task[core] == task) {
        nemo_el0_irq_task[core] = NULL;
        extern bool nemo_el0_tick_account(struct TaskFrame *frame);
        if (nemo_el0_tick_account(frame)) return;
    }
    frame->handler = (void (*)(void *))nemo_el0_return;
    frame->state = 0;
    extern bool nemo_core_has_local_work(unsigned int core);
    if (nemo_core_of(core)->ctx.el0_sync_task == task &&
        !(__atomic_load_n(ti_flags, __ATOMIC_RELAXED) &
          (1UL << NEMO_TIF_FOREIGN_FPSTATE)) &&
        !nemo_core_has_local_work(core)) {
        nemo_core_of(core)->ctx.el0_sync_ret = frame;
        return;
    }
    if (!nemo_core_of(core)->ctx.el0_sync_task && !nemo_core_has_local_work(core))
        __attribute__((musttail)) return nemo_el0_return(frame);
    extern void nemo_el0_requeue_here(void *frame);
    nemo_el0_requeue_here(frame);
}

// What every return to EL0 does before the eret; the task to return to.
// Whether the task is being single-stepped (ptrace's PTRACE_SINGLESTEP):
// MDSCR_EL1.SS is set for its return to EL0 and cleared when it traps back,
// as ret_to_user's enable_step_tsk and kernel_entry's disable_step_tsk do.
static inline bool nemo_el0_stepping(void *task) {
    return __atomic_load_n((unsigned long *)((char *)task + NEMO_TASK_TI_FLAGS_OFFSET),
                           __ATOMIC_RELAXED) & (1UL << NEMO_TIF_SINGLESTEP);
}

// kernel_entry's and kernel_exit's per-task work that entry.S does in
// assembly: the Spectre-v4 firmware call and the MTE asynchronous tag-fault
// check, as Linux's alternatives enable them (tools/linux-shim/nemo-vectors.S).
extern void nemo_el0_entry_work(void *task);
extern void nemo_el0_exit_work(void *task);

static void *nemo_el0_leave(struct TaskFrame *frame) {
    void *task = frame->virtual_task_struct;
    if (!frame->on_stack) slab_free_frame(frame);
    char *regs = nemo_task_regs(task);
    uint64_t pstate = *(uint64_t *)(regs + NEMO_PT_REGS_PSTATE_OFFSET);
    if ((pstate & NEMO_PSR_MODE_MASK) != 0)
        nemo_el0_fatal("pt_regs do not describe EL0", task);
    if (nemo_el0_stepping(task)) {
        uint64_t mdscr;
        __asm__ volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
        __asm__ volatile("msr mdscr_el1, %0" :: "r"(mdscr | NEMO_MDSCR_EL1_SS));
    }
    nemo_el0_exit_work(task);
    nemo_this_core()->ctx.el0_task = task;
    return task;
}

// ret_to_user's last look: interrupts masked from here to the eret. Exit work
// that came after Linux's look -- an interrupt taken while the event loop
// dispatched this return with interrupts enabled -- sends the task through
// that work again before the return is retried (nemo_el0_resume).
// TIF_FOREIGN_FPSTATE is not work here: the eret loads that state from memory,
// unless the flag is clear -- the registers hold it then, since a task leaving
// the core sets it (nemo_leave_cpu) and nemoOS's own code uses no FP/SIMD
// register. jump_to_el0_regs returns after nemo_el0_trap, on the next trap.
static void nemo_el0_return(struct TaskFrame *frame) {
    __asm__ volatile("msr daifset, #3" ::: "memory");
    void *task = frame->virtual_task_struct;
    if (__atomic_load_n((unsigned long *)((char *)task + NEMO_TASK_TI_FLAGS_OFFSET),
                        __ATOMIC_RELAXED) &
        (NEMO_EXIT_TO_USER_MODE_WORK & ~(1UL << NEMO_TIF_FOREIGN_FPSTATE))) {
        frame->handler = (void (*)(void *))nemo_el0_resume;
        frame->state = 0;
        struct TaskFrame *exitw = nemo_call_frame_below(
            frame, (const void *)asm_exit_to_user_mode,
            nemo_cps_frame_bytes((const void *)asm_exit_to_user_mode, 256), frame);
        if (!exitw) nemo_el0_fatal("no frame", task);
        *(char **)((char *)exitw + 48) = nemo_task_regs(task);
        __attribute__((musttail)) return nemo_trampoline(exitw);
    }
    task = nemo_el0_leave(frame);
    uint64_t tls = *(const uint64_t *)((char *)task + NEMO_TASK_USER_TLS_OFFSET);
    bool fp_live = !(__atomic_load_n((unsigned long *)((char *)task + NEMO_TASK_TI_FLAGS_OFFSET),
                                     __ATOMIC_RELAXED) & (1UL << NEMO_TIF_FOREIGN_FPSTATE));
    jump_to_el0_regs(nemo_task_regs(task), fp_live ? NULL : nemo_task_fpsimd(task), tls);
}

// The trap handler's frame under `top`, its return's or its segment's.
static struct TaskFrame *nemo_el0_handler_under(uintptr_t top, struct TaskFrame *ret,
                                                void (*entry)(struct TaskFrame *),
                                                unsigned long hb) {
    struct TaskFrame *handler = (struct TaskFrame *)((top - hb) & ~(uintptr_t)15);
    handler->handler = (void (*)(void *))entry;
    handler->parent_job = ret;
    handler->state = 0;
    handler->on_stack = 1;
    handler->virtual_task_struct = ret->virtual_task_struct;
    handler->yield_val = 0;
    return handler;
}

// The return of a trap whose chain ran in a stack segment (nemo_el0_trap):
// the chain has returned, so the segment goes back before the return goes on.
struct nemo_el0_seg_ret {
    struct TaskFrame frame;
    uintptr_t segment_top;
};

extern uintptr_t nemo_trap_segment_take(void);
extern void nemo_trap_segment_put(uintptr_t top);

static void nemo_el0_seg_resume(struct TaskFrame *frame) {
    nemo_trap_segment_put(((struct nemo_el0_seg_ret *)frame)->segment_top);
    __attribute__((musttail)) return nemo_el0_resume(frame);
}

// A trap's return frame size: nemo_el0_resume's frame, or the segment's
// return when that is larger.
static unsigned long nemo_el0_ret_bytes;

// Where nemo_el0_trap put the task's return frame (nemo_el0_stack_frame_sized).
static struct TaskFrame *nemo_el0_ret_frame(void *task) {
    uintptr_t top = (uintptr_t)nemo_task_regs(task);
    return (struct TaskFrame *)((top - nemo_el0_ret_bytes) & ~(uintptr_t)15);
}

// A task that dies inside a trap's chain run in a segment: nothing returns
// through its return frame now, so the segment goes back here.
void nemo_el0_release_trap_segment(void *task) {
    if (!nemo_el0_ret_bytes ||
        (*(const uint32_t *)((const char *)task + NEMO_TASK_FLAGS_OFFSET) & NEMO_PF_KTHREAD))
        return;
    struct TaskFrame *ret = nemo_el0_ret_frame(task);
    if (ret->handler != (void (*)(void *))nemo_el0_seg_resume) return;
    ret->handler = (void (*)(void *))nemo_el0_resume;
    nemo_trap_segment_put(((struct nemo_el0_seg_ret *)ret)->segment_top);
}

// A trap from EL0 on a core that has no task there: nothing to save to.
void nemo_el0_trap_without_task(void) {
    nemo_el0_fatal("trap from EL0 with no task", NULL);
}

// Called by the EL0 vectors (boot.S EL0_ENTRY) once they have saved the task's
// registers and FP/SIMD state (TIF_FOREIGN_FPSTATE says which); kind is 0 for a
// synchronous exception, 1 for an interrupt, which preempts the task if other
// work waits. sp_el0 holds the user stack, so the next dispatch installs the
// task again. The return goes at the top of the empty kernel stack; a
// synchronous trap's handler in a stack segment when the core has one to
// spare, else under the return. The handler runs now, while ESR_EL1, FAR_EL1
// and the GIC ack are this trap's. Returns the task to go back to EL0 at
// once, or NULL.
void *nemo_el0_trap(void *task, unsigned long kind) {
    nemo_el0_entry_work(task);
    unsigned int core = get_core_id();
    nemo_core_of(core)->ctx.el0_task = NULL;
    nemo_core_of(core)->ctx.installed = NULL;
    if (nemo_el0_stepping(task)) {
        uint64_t mdscr;
        __asm__ volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
        __asm__ volatile("msr mdscr_el1, %0\n\tisb" :: "r"(mdscr & ~(uint64_t)NEMO_MDSCR_EL1_SS)
                         : "memory");
    }

    char *regs = nemo_task_regs(task);
    *(int32_t *)(regs + NEMO_PT_REGS_SYSCALLNO_OFFSET) = NEMO_NO_SYSCALL;
    __builtin_memset(regs + NEMO_PT_REGS_STACKFRAME_OFFSET, 0, 16);
    *(uint64_t *)(regs + NEMO_PT_REGS_STACKFRAME_TYPE_OFFSET) =
        NEMO_FRAME_META_TYPE_FINAL;

    uint64_t tls;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tls));
    *(uint64_t *)((char *)task + NEMO_TASK_USER_TLS_OFFSET) = tls;

    extern void nemo_request_resched(void *task);
    if (kind) {
        nemo_el0_irq_task[core] = task;
        nemo_request_resched(task);
    }
    static unsigned long entry_bytes[2];
    void (*entry)(struct TaskFrame *) =
        kind ? el0t_64_irq_handler : el0t_64_sync_handler;
    unsigned long hb = entry_bytes[kind ? 1 : 0];
    if (!hb) hb = entry_bytes[kind ? 1 : 0] =
        (nemo_cps_frame_bytes((const void *)entry, 256) + 15) & ~15UL;
    if (!nemo_el0_ret_bytes) {
        unsigned long rb = nemo_cps_frame_bytes((const void *)nemo_el0_resume, 256);
        nemo_el0_ret_bytes = rb > sizeof(struct nemo_el0_seg_ret) ? rb : sizeof(struct nemo_el0_seg_ret);
    }
    struct TaskFrame *ret =
        nemo_el0_stack_frame_sized(nemo_el0_resume, task, NULL, nemo_el0_ret_bytes);
    bool fits = hb <= NEMO_TASK_PT_REGS_OFFSET / 2;
    uintptr_t seg = kind || !fits ? 0 : nemo_trap_segment_take();
    struct TaskFrame *handler;
    if (seg) {
        ret->handler = (void (*)(void *))nemo_el0_seg_resume;
        ((struct nemo_el0_seg_ret *)ret)->segment_top = seg;
        handler = nemo_el0_handler_under(seg, ret, entry, hb);
    } else {
        handler = fits ? nemo_el0_handler_under((uintptr_t)ret, ret, entry, hb)
                       : nemo_call_frame_below(ret, (const void *)entry, hb, ret);
    }
    if (!handler) nemo_el0_fatal("no frame", task);
    *(char **)((char *)handler + 48) = regs;
    nemo_core_of(core)->ctx.el0_sync_task = task;
    extern void nemo_el0_enter(struct TaskFrame *frame);
    extern void nemo_cps_call(void (*fn)(struct TaskFrame *), struct TaskFrame *frame);
    nemo_cps_call(nemo_el0_enter, handler);
    nemo_core_of(core)->ctx.el0_sync_task = NULL;
    struct TaskFrame *back = nemo_core_of(core)->ctx.el0_sync_ret;
    if (!back) return NULL;
    nemo_core_of(core)->ctx.el0_sync_ret = NULL;
    return nemo_el0_leave(back);
}

// Linux's ret_from_fork for every task copy_process makes: schedule_tail less
// finish_task_switch (set_child_tid through Linux's own __arch_copy_to_user,
// so a copy-on-write fault is handled as any uaccess fault, then
// calculate_sigpending), the function copy_thread put in x19 with x20, then
// ret_to_user. State 0 asks for the pid (PIDTYPE_PID, its own namespace), 1
// writes it, 2 recalculates sigpending, 3 runs the function, 4 enters EL0; the
// pid is at +48, set_child_tid at +56, a child's result in r0.
static void nemo_el0_child_start(struct TaskFrame *frame, int64_t r0) {
    void *task = frame->virtual_task_struct;
    struct TaskFrame *call;
    switch (frame->state) {
    case 0: {
        void *tidp = *(void **)((char *)task + NEMO_TASK_SET_CHILD_TID_OFFSET);
        *(void **)((char *)frame + 56) = tidp;
        if (!tidp) { frame->state = 2; __attribute__((musttail)) return nemo_el0_child_start(frame, 0); }
        frame->state = 1;
        call = nemo_el0_frame(__task_pid_nr_ns, task, frame);
        *(void **)((char *)call + 48) = task;
        *(int64_t *)((char *)call + 56) = 0;
        *(void **)((char *)call + 64) = NULL;
        __attribute__((musttail)) return NEMO_TAIL_FRAME_ONLY(nemo_trampoline, call);
    }
    case 1:
        *(int32_t *)((char *)frame + 48) = (int32_t)r0;
        frame->state = 2;
        call = nemo_el0_frame(nemo_cps_arch_copy_to_user, task, frame);
        *(void **)((char *)call + 48) = *(void **)((char *)frame + 56);
        *(void **)((char *)call + 56) = (char *)frame + 48;
        *(unsigned long *)((char *)call + 64) = sizeof(int32_t);
        __attribute__((musttail)) return NEMO_TAIL_FRAME_ONLY(nemo_trampoline, call);
    case 2:
        frame->state = 3;
        call = nemo_el0_frame(calculate_sigpending, task, frame);
        __attribute__((musttail)) return NEMO_TAIL_FRAME_ONLY(nemo_trampoline, call);
    case 3: {
        frame->state = 4;
        const char *cc = (char *)task + NEMO_TASK_CPU_CONTEXT_OFFSET;
        void (*fn)(struct TaskFrame *) =
            *(void (**)(struct TaskFrame *))(cc + NEMO_CPU_CONTEXT_X19_OFFSET);
        if (!fn) __attribute__((musttail)) return NEMO_TAIL_FRAME_ONLY(nemo_el0_return, frame);
        call = nemo_el0_stack_frame(fn, task, frame);
        *(void **)((char *)call + 48) =
            *(void *const *)(cc + NEMO_CPU_CONTEXT_X20_OFFSET);
        __attribute__((musttail)) return NEMO_TAIL_FRAME_ONLY(nemo_trampoline, call);
    }
    default:
        __attribute__((musttail)) return NEMO_TAIL_FRAME_ONLY(nemo_el0_return, frame);
    }
}

// A task copy_process made, now runnable: wake_up_new_task's part. Its preempt
// count starts at zero, where finish_task_switch and schedule_tail's
// preempt_enable() would bring FORK_PREEMPT_COUNT.
void nemo_el0_start_child(void *task) {
    *(int32_t *)((char *)task + NEMO_TASK_TI_PREEMPT_OFFSET) = 0;
    enqueue_task_global(nemo_el0_frame(
        (void (*)(struct TaskFrame *))(void *)nemo_el0_child_start, task, NULL));
}
