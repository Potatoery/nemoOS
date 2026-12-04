// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// call_protocol: the CPS call protocol alone, on the host, against plain calls.
//
//   cc -O2 -o call_protocol tools/bench/cps_prototypes/call_protocol.c && ./call_protocol [depth] [reps]
//
// A binary call tree of the given depth (2^depth - 1 calls per rep) is run
// three ways: as ordinary C calls; as CPS state machines whose calls and
// returns go through one trampoline, the way NemoCPSPass lowers Linux; and
// as CPS state machines whose calls branch to the callee directly. Frames
// come from a per-size LIFO cache, as nemoOS's per-core magazines give them.
// The point is to price the protocol without QEMU in the way.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

struct TaskFrame {
    void (*handler)(struct TaskFrame *);
    struct TaskFrame *parent_job;
    int32_t state;
    int32_t pad;
    void *virtual_task_struct;
    int32_t virtual_cpu_id;
    int32_t pad2;
    int64_t yield_val;
};

struct node_frame {
    struct TaskFrame h;
    int64_t depth;          // argument
    int64_t acc;            // value live across the calls
    char spill[256 - 48 - 16];
};

static void *cache[64];
static int cached;
static void *task = (void *)0x1234;
static void *volatile cur_task = (void *)0x1234;
static void *volatile inst_task = (void *)0x1234;

__attribute__((noinline)) static void *frame_alloc(unsigned long size) {
    (void)size;
    void *f = cached ? cache[--cached] : malloc(256);
    __builtin_memset(f, 0, sizeof(struct TaskFrame));
    return f;
}

__attribute__((noinline)) static void frame_free(void *f) {
    if (cached < 64) cache[cached++] = f;
    else free(f);
}

static struct TaskFrame *done;
static void finish(struct TaskFrame *f) { done = f; }

__attribute__((noinline)) void trampoline(struct TaskFrame *f) {
    void *want = f->virtual_task_struct;
    if (want && want == inst_task && want == cur_task)
        __attribute__((musttail)) return f->handler(f);
    __attribute__((musttail)) return f->handler(f);
}

#define NODE(name, CALL)                                                     \
    void name(struct TaskFrame *tf) {                                        \
        struct node_frame *f = (struct node_frame *)tf;                      \
        struct node_frame *c;                                                \
        switch (f->h.state) {                                                \
        case 0:                                                              \
            if (f->depth == 0) { f->acc = 1; goto ret; }                     \
            f->acc = 0;                                                      \
            c = frame_alloc(sizeof *c);                                      \
            c->h.handler = name; c->h.parent_job = tf; c->h.state = 0;       \
            c->h.virtual_task_struct = f->h.virtual_task_struct;             \
            c->h.virtual_cpu_id = f->h.virtual_cpu_id; c->h.yield_val = 0;   \
            c->depth = f->depth - 1;                                         \
            f->h.state = 1;                                                  \
            CALL(name, c);                                                   \
        case 1:                                                              \
            f->acc += f->h.yield_val;                                        \
            c = frame_alloc(sizeof *c);                                      \
            c->h.handler = name; c->h.parent_job = tf; c->h.state = 0;       \
            c->h.virtual_task_struct = f->h.virtual_task_struct;             \
            c->h.virtual_cpu_id = f->h.virtual_cpu_id; c->h.yield_val = 0;   \
            c->depth = f->depth - 1;                                         \
            f->h.state = 2;                                                  \
            CALL(name, c);                                                   \
        case 2:                                                              \
            f->acc += f->h.yield_val + 1;                                    \
        ret: {                                                               \
            struct TaskFrame *p = f->h.parent_job;                           \
            p->yield_val = f->acc;                                           \
            frame_free(f);                                                   \
            __attribute__((musttail)) return trampoline(p);                  \
        }                                                                    \
        }                                                                    \
    }

#define VIA_TRAMPOLINE(name, c)                                              \
    __attribute__((musttail)) return trampoline(&(c)->h)
#define DIRECT(name, c)                                                      \
    do {                                                                     \
        void *w_ = (c)->h.virtual_task_struct;                               \
        if (w_ && w_ == inst_task && w_ == cur_task)                         \
            __attribute__((musttail)) return name(&(c)->h);                  \
        __attribute__((musttail)) return trampoline(&(c)->h);                \
    } while (0)

void node_tramp(struct TaskFrame *tf);
void node_direct(struct TaskFrame *tf);
NODE(node_tramp, VIA_TRAMPOLINE)
NODE(node_direct, DIRECT)

__attribute__((noinline)) static int64_t plain(int64_t depth) {
    __asm__ volatile("" : "+r"(depth));     // keep the calls calls
    if (depth == 0) return 1;
    int64_t a = plain(depth - 1);
    int64_t b = plain(depth - 1);
    return a + b + 1;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int64_t run_cps(void (*root)(struct TaskFrame *), int64_t depth) {
    struct TaskFrame top = { finish, 0, 0, 0, task, 0, 0, 0 };
    struct node_frame *c = frame_alloc(sizeof *c);
    c->h.handler = root; c->h.parent_job = &top; c->h.state = 0;
    c->h.virtual_task_struct = task; c->depth = depth;
    trampoline(&c->h);
    return top.yield_val;
}

int main(int argc, char **argv) {
    int64_t depth = argc > 1 ? atol(argv[1]) : 16;
    long reps = argc > 2 ? atol(argv[2]) : 50;
    double calls = (double)((1L << depth) - 1) * reps;
    for (int round = 0; round < 3; round++) {
        double t0 = now(); int64_t s = 0;
        for (long r = 0; r < reps; r++) s += plain(depth);
        double t1 = now();
        for (long r = 0; r < reps; r++) s += run_cps(node_tramp, depth);
        double t2 = now();
        for (long r = 0; r < reps; r++) s += run_cps(node_direct, depth);
        double t3 = now();
        printf("plain %.2f ns/call  cps-trampoline %.2f  cps-direct %.2f  (%lld)\n",
               (t1 - t0) * 1e9 / calls, (t2 - t1) * 1e9 / calls,
               (t3 - t2) * 1e9 / calls, (long long)s);
    }
    return 0;
}
