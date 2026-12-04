// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// Driver for return_stack.S: the same call tree as call_protocol.c.
//
//   cc -O2 -o return_stack tools/bench/cps_prototypes/return_stack.S tools/bench/cps_prototypes/return_stack_main.c && ./return_stack
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

struct frame { void *cont; struct frame *parent; int64_t depth, acc, yield_val; char pad[256 - 40]; };

void *cpsras_cache[64];
uint32_t cpsras_count;
void cpsras_ret(struct frame *f);
void cpsras_br(struct frame *f);

// The root is called from C; its return lands back here, with x0 = the top
// frame, which C ignores.
static int64_t run(void (*node)(struct frame *), int64_t depth) {
    struct frame top = {0};
    struct frame *f = cpsras_cache[--cpsras_count];
    f->parent = &top;
    f->depth = depth;
    node(f);
    return top.yield_val;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    int64_t depth = argc > 1 ? atol(argv[1]) : 16;
    long reps = argc > 2 ? atol(argv[2]) : 100;
    if (depth > 60) return 1;
    for (int i = 0; i < 64; i++) cpsras_cache[i] = malloc(sizeof(struct frame));
    cpsras_count = 64;
    double calls = (double)((1L << depth) - 1) * reps;
    for (int round = 0; round < 3; round++) {
        int64_t s = 0;
        double t0 = now();
        for (long r = 0; r < reps; r++) s += run(cpsras_ret, depth);
        double t1 = now();
        for (long r = 0; r < reps; r++) s += run(cpsras_br, depth);
        double t2 = now();
        printf("cps bl/ret %.2f ns/call  cps bl/br %.2f  (%lld)\n",
               (t1 - t0) * 1e9 / calls, (t2 - t1) * 1e9 / calls, (long long)s);
    }
    return 0;
}
