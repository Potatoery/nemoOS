// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// call_conventions: candidate CPS calling conventions, priced on the host against
// plain calls and against the protocol nemoOS uses (tools/bench/cps_prototypes/call_protocol.c).
//
//   cc -O2 -o call_conventions tools/bench/cps_prototypes/call_conventions.c && ./call_conventions [depth] [reps]
//
// The same binary call tree in every variant (2^depth - 1 calls per rep):
//
//   plain     ordinary C calls, the native reference.
//   heap      today's protocol: a heap frame per call from a LIFO cache,
//             header and arguments written to it, entry and return through
//             one trampoline, the state dispatched by a switch, the result
//             through the parent's frame.
//   heapreg   heap frames from the same cache, but registers and direct
//             returns as in "stack": what the frame stack alone buys.
//   stack     a frame per call on the chain's own contiguous frame stack,
//             bumped through a pointer passed in a register; arguments and
//             the result in registers; a return is a direct tail call of
//             the caller's continuation function, whose address the frame
//             holds. Only what lives across the call (the continuation, the
//             depth, the partial sum) is in the frame.
//
// Every variant can suspend: in "stack", a chain's frames are one region
// that stays where it is while the chain waits, and resuming is calling the
// continuation at the top.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef uint64_t u64;

// ---- plain ------------------------------------------------------------
__attribute__((noinline)) static u64 plain(u64 d) {
    __asm__ volatile("" : "+r"(d));
    if (d == 0) return 1;
    u64 a = plain(d - 1);
    u64 b = plain(d - 1);
    return a + b + 1;
}

// ---- heap: today's protocol ---------------------------------------------
struct tf { void (*handler)(struct tf *); struct tf *parent; int32_t state, pad;
            void *vts; int32_t cpu, pad2; int64_t yield; };
struct hf { struct tf h; u64 depth, acc; char spill[256 - 48 - 16]; };
static void *cache[64]; static int cached;
static void *const task = (void *)0x1234;
static void *volatile cur = (void *)0x1234, *volatile inst = (void *)0x1234;
__attribute__((noinline)) static void *halloc(void) {
    void *f = cached ? cache[--cached] : malloc(256);
    __builtin_memset(f, 0, sizeof(struct tf));
    return f;
}
__attribute__((noinline)) static void hfree(void *f) { if (cached < 64) cache[cached++] = f; else free(f); }
__attribute__((noinline)) void tramp(struct tf *f) {
    void *w = f->vts;
    if (w && w == inst && w == cur) __attribute__((musttail)) return f->handler(f);
    __attribute__((musttail)) return f->handler(f);
}
void hnode(struct tf *tf) {
    struct hf *f = (struct hf *)tf, *c;
    switch (f->h.state) {
    case 0:
        if (f->depth == 0) { f->acc = 1; goto ret; }
        f->acc = 0;
        c = halloc(); c->h.handler = hnode; c->h.parent = tf; c->h.vts = f->h.vts; c->depth = f->depth - 1;
        f->h.state = 1; __attribute__((musttail)) return tramp(&c->h);
    case 1:
        f->acc += f->h.yield;
        c = halloc(); c->h.handler = hnode; c->h.parent = tf; c->h.vts = f->h.vts; c->depth = f->depth - 1;
        f->h.state = 2; __attribute__((musttail)) return tramp(&c->h);
    case 2:
        f->acc += f->h.yield + 1;
    ret: {
        struct tf *p = f->h.parent; p->yield = f->acc; hfree(f);
        __attribute__((musttail)) return tramp(p);
    } }
}
static int64_t hresult;
static void hdone(struct tf *f) { hresult = f->yield; }
static u64 run_heap(u64 depth) {
    struct tf top = { hdone, 0, 0, 0, task, 0, 0, 0 };
    struct hf *c = halloc(); c->h.handler = hnode; c->h.parent = &top; c->h.vts = task; c->depth = depth;
    tramp(&c->h);
    return (u64)top.yield;
}

// ---- stack: frames on the chain's frame stack, registers for values ------
// One signature for every function and continuation, as a single
// ABI, but with registers: (frame stack top, frame of the callee or of the
// continuation's owner, two values). A call passes its arguments in the two
// values; a continuation receives the result in the first.
typedef void (*cps4)(char *sp, void *f, u64 a, u64 b);
struct sf { cps4 k; void *kf; u64 depth, acc; };   // what lives across a call
static void snode(char *sp, void *kf, u64 depth, u64 k);
static void sc2(char *sp, void *pf, u64 r, u64 unused) {
    struct sf *f = pf; (void)unused;
    u64 res = f->acc + r + 1;
    __attribute__((musttail)) return f->k((char *)(f + 1), f->kf, res, 0);   // pop, return
}
static void sc1(char *sp, void *pf, u64 r, u64 unused) {
    struct sf *f = pf; (void)unused;
    f->acc = r;
    __attribute__((musttail)) return snode(sp, f, f->depth - 1, (u64)sc2);
}
__attribute__((noinline)) static void snode(char *sp, void *kf, u64 depth, u64 k) {
    if (depth == 0) __attribute__((musttail)) return ((cps4)k)(sp, kf, 1, 0);
    struct sf *f = (struct sf *)sp - 1;                    // push
    f->k = (cps4)k; f->kf = kf; f->depth = depth;
    __attribute__((musttail)) return snode((char *)f, f, depth - 1, (u64)sc1);
}
static u64 sresult;
static void sdone(char *sp, void *kf, u64 r, u64 u) { (void)sp; (void)kf; (void)u; sresult = r; }
static char chain_stack[1 << 20];
static u64 run_stack(u64 depth) { snode(chain_stack + sizeof chain_stack, 0, depth, (u64)sdone); return sresult; }


// ---- heapreg: heap frames as today, but values in registers and returns ---
// direct: the frame holds the caller's continuation (function, frame) and
// what lives across a call; arguments and the result travel in registers;
// no trampoline, no header zeroing. Isolates what registers and direct
// returns buy from what the frame stack buys.
struct hrf { cps4 k; void *kf; u64 depth, acc; char pad[256 - 32]; };
static void hrnode(char *unused, void *kf, u64 depth, u64 k);
static void hrc2(char *unused, void *pf, u64 r, u64 u2) {
    struct hrf *f = pf; (void)unused; (void)u2;
    u64 res = f->acc + r + 1; cps4 k = f->k; void *kf = f->kf;
    hfree(f);
    __attribute__((musttail)) return k(0, kf, res, 0);
}
static void hrc1(char *unused, void *pf, u64 r, u64 u2) {
    struct hrf *f = pf; (void)unused; (void)u2;
    f->acc = r;
    __attribute__((musttail)) return hrnode(0, f, f->depth - 1, (u64)hrc2);
}
__attribute__((noinline)) static void hrnode(char *unused, void *kf, u64 depth, u64 k) {
    (void)unused;
    if (depth == 0) __attribute__((musttail)) return ((cps4)k)(0, kf, 1, 0);
    struct hrf *f = halloc();
    f->k = (cps4)k; f->kf = kf; f->depth = depth;
    __attribute__((musttail)) return hrnode(0, f, depth - 1, (u64)hrc1);
}
static u64 run_heapreg(u64 depth) { hrnode(0, 0, depth, (u64)sdone); return sresult; }

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(int argc, char **argv) {
    u64 depth = argc > 1 ? strtoull(argv[1], 0, 10) : 16;
    long reps = argc > 2 ? atol(argv[2]) : 100;
    double calls = (double)((1ull << depth) - 1) * reps;
    for (int round = 0; round < 3; round++) {
        u64 s = 0; double t0 = now();
        for (long r = 0; r < reps; r++) s += plain(depth);
        double t1 = now();
        for (long r = 0; r < reps; r++) s += run_heap(depth);
        double t2 = now();
        for (long r = 0; r < reps; r++) s += run_stack(depth);
        double t3 = now();
        for (long r = 0; r < reps; r++) s += run_heapreg(depth);
        double t4 = now();
        printf("plain %.2f ns/call  heap(today) %.2f  heap+registers %.2f  stack+registers %.2f  (%llu)\n",
               (t1 - t0) * 1e9 / calls, (t2 - t1) * 1e9 / calls, (t4 - t3) * 1e9 / calls,
               (t3 - t2) * 1e9 / calls, (unsigned long long)s);
    }
    return 0;
}
