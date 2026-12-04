// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// wakelat: the latency from a futex wake to the woken thread running, as a
// distribution, for comparing nemoOS's switch path with native Linux's.
//
//   wakelat <pairs> <wakes-per-pair> <spinners> [gap-us]
//
// Each pair is a sleeper and a waker. The sleeper announces it is about to
// wait and blocks in FUTEX_WAIT; the waker, once the sleeper has announced
// it, spins for gap-us (default 50), reads the clock, publishes the
// reading and wakes it. The sleeper reads the clock as soon as it runs; the
// difference is one sample. Spinners are threads that only burn CPU, the
// load under which the wakes happen. Prints percentiles of the samples in
// nanoseconds; the histogram has 1 us buckets up to 200 us and doubling
// buckets above, so a percentile is the upper bound of its bucket.
//
// Static, no libc, raw syscalls, built like /init (tools/bench/programs/pingpong.c).
typedef unsigned long u64;
typedef long s64;
typedef unsigned int u32;

static s64 sys(s64 n, s64 a, s64 b, s64 c, s64 d, s64 e) {
    register s64 x8 __asm__("x8") = n;
    register s64 x0 __asm__("x0") = a;
    register s64 x1 __asm__("x1") = b;
    register s64 x2 __asm__("x2") = c;
    register s64 x3 __asm__("x3") = d;
    register s64 x4 __asm__("x4") = e;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory");
    return x0;
}
#define SYS_write 64
#define SYS_exit 93
#define SYS_exit_group 94
#define SYS_futex 98
#define SYS_clock_gettime 113
#define SYS_mmap 222
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129

// The compiler may turn a zeroing loop into a call.
void *memset(void *d, int c, unsigned long n) {
    volatile unsigned char *p = d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

static u64 now_ns(void) {
    s64 ts[2];
    sys(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (s64)ts, 0, 0, 0);
    return (u64)ts[0] * 1000000000u + (u64)ts[1];
}
static void put(const char *s) { u64 n = 0; while (s[n]) n++; sys(SYS_write, 1, (s64)s, (s64)n, 0, 0); }
static void put_u(u64 v) {
    char b[24]; int i = 23; b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    put(b + i);
}
static u64 atou(const char *s) { u64 v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (u64)(*s++ - '0'); return v; }
static void *map(u64 bytes) {
    s64 p = sys(SYS_mmap, 0, (s64)bytes, 3, 0x22 /* PRIVATE|ANON */, -1);
    if (p < 0 && p > -4096) { put("wakelat: mmap\n"); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
    return (void *)p;
}
static s64 spawn(void (*fn)(void *), void *arg, void *stack_top) {
    register s64 x8 __asm__("x8") = 220;                                  /* clone */
    register s64 x0 __asm__("x0") = 0x00010f00;  /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */
    register s64 x1 __asm__("x1") = (s64)stack_top;
    register s64 x2 __asm__("x2") = 0, x3 __asm__("x3") = 0, x4 __asm__("x4") = 0;
    register void (*x9)(void *) __asm__("x9") = fn;
    register void *x10 __asm__("x10") = arg;
    __asm__ volatile(
        "svc #0\n\t"
        "cbnz x0, 1f\n\t"
        "mov x0, x10\n\t"
        "blr x9\n\t"
        "mov x0, #0\n\t"
        "mov x8, #93\n\t"
        "svc #0\n\t"
        "1:"
        : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x9), "r"(x10)
        : "memory", "x30");
    return x0;
}

#define LINEAR 200                 /* 1 us buckets below 200 us */
#define LOG 24                     /* doubling above */
#define NB (LINEAR + LOG)
static u32 bucket(u64 ns) {
    u64 us = ns / 1000;
    if (us < LINEAR) return (u32)us;
    u32 b = LINEAR; u64 top = 2 * LINEAR;
    while (us >= top && b < NB - 1) { top *= 2; b++; }
    return b;
}
static u64 bucket_top_ns(u32 b) {
    if (b < LINEAR) return (u64)(b + 1) * 1000;
    return (u64)LINEAR * 1000 << (b - LINEAR + 1);
}

struct pair {
    volatile u32 word;             /* 0 asleep or about to be, 1 woken */
    volatile u32 ready;            /* the sleeper is about to wait */
    volatile u64 t0;
    u64 wakes, gap_ns;
    volatile u32 *done;
    u64 hist[NB];
} __attribute__((aligned(128)));

static void sleeper(void *arg) {
    struct pair *p = (struct pair *)arg;
    for (u64 i = 0; i < p->wakes; i++) {
        __atomic_store_n(&p->ready, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&p->word, __ATOMIC_ACQUIRE) == 0)
            sys(SYS_futex, (s64)&p->word, FUTEX_WAIT_PRIVATE, 0, 0, 0);
        u64 t1 = now_ns();
        u64 t0 = p->t0;
        p->hist[bucket(t1 > t0 ? t1 - t0 : 0)]++;
        __atomic_store_n(&p->word, 0, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(p->done, 1, __ATOMIC_RELEASE);
    sys(SYS_futex, (s64)p->done, FUTEX_WAKE_PRIVATE, 1, 0, 0);
}

static void waker(void *arg) {
    struct pair *p = (struct pair *)arg;
    for (u64 i = 0; i < p->wakes; i++) {
        while (!__atomic_load_n(&p->ready, __ATOMIC_ACQUIRE)) ;
        __atomic_store_n(&p->ready, 0, __ATOMIC_RELAXED);
        // Let the sleeper get into FUTEX_WAIT, and space the samples.
        u64 until = now_ns() + p->gap_ns;
        while (now_ns() < until) ;
        p->t0 = now_ns();
        __atomic_store_n(&p->word, 1, __ATOMIC_RELEASE);
        sys(SYS_futex, (s64)&p->word, FUTEX_WAKE_PRIVATE, 1, 0, 0);
    }
}

static volatile u32 stop_spinners;
static void spinner(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&stop_spinners, __ATOMIC_RELAXED)) ;
}

__attribute__((used)) static void main2(u64 *sp) {
    s64 argc = (s64)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc < 4) { put("usage: wakelat <pairs> <wakes-per-pair> <spinners> [gap-us]\n"); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
    u64 np = atou(argv[1]), wakes = atou(argv[2]), ns = atou(argv[3]);
    u64 gap = argc > 4 ? atou(argv[4]) : 50;
    struct pair *pairs = map(sizeof(struct pair) * np);
    volatile u32 *done = map(4096);
    char *stacks = map((2 * np + ns) * 65536);
    u64 k = 0;
    for (u64 i = 0; i < ns; i++) spawn(spinner, 0, stacks + (++k) * 65536);
    for (u64 i = 0; i < np; i++) {
        pairs[i].wakes = wakes; pairs[i].gap_ns = gap * 1000; pairs[i].done = done;
        spawn(sleeper, &pairs[i], stacks + (++k) * 65536);
        spawn(waker, &pairs[i], stacks + (++k) * 65536);
    }
    for (;;) {
        u32 d = *done;
        if (d >= np) break;
        sys(SYS_futex, (s64)done, FUTEX_WAIT_PRIVATE, d, 0, 0);
    }
    __atomic_store_n(&stop_spinners, 1, __ATOMIC_RELAXED);
    u64 hist[NB] = {0}, total = 0;
    for (u64 i = 0; i < np; i++)
        for (u32 b = 0; b < NB; b++) { hist[b] += pairs[i].hist[b]; total += pairs[i].hist[b]; }
    static const u64 q[] = { 500, 900, 990, 999, 1000 };        /* per mille */
    static const char *const qn[] = { "p50", "p90", "p99", "p99.9", "max" };
    put("wakelat pairs="); put_u(np); put(" wakes="); put_u(wakes); put(" spinners="); put_u(ns);
    put(" gap_us="); put_u(gap);
    for (u32 j = 0; j < 5; j++) {
        u64 want = q[j] == 1000 ? total : (total * q[j] + 999) / 1000, acc = 0;
        u32 b = 0;
        for (; b < NB; b++) { acc += hist[b]; if (acc >= want) break; }
        put(" "); put(qn[j]); put("_ns<="); put_u(bucket_top_ns(b < NB ? b : NB - 1));
    }
    put("\n");
    sys(SYS_exit_group, 0, 0, 0, 0, 0);
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tbl main2\n");
