// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// tpool: a thread pool, the shape of a server or a runtime's executor.
//
//   tpool <workers> <producers> <jobs> <work-us>
//
// <producers> threads submit <jobs> jobs in total to one queue guarded by a
// futex mutex; <workers> threads wait on a futex condition variable for work,
// take a job, spin for <work-us> microseconds of computation and take the
// next. Every thread is a real thread (CLONE_VM | CLONE_THREAD) of one
// process. Prints the jobs per second and the latency from submission to the
// start of the job: mean, p50 and p99 (log2 buckets, upper bound).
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

static u64 now_ns(void) {
    s64 ts[2];
    sys(SYS_clock_gettime, 1, (s64)ts, 0, 0, 0);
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
    if (p < 0 && p > -4096) { put("tpool: mmap\n"); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
    return (void *)p;
}
static void fwait(volatile u32 *w, u32 v) { sys(SYS_futex, (s64)w, FUTEX_WAIT_PRIVATE, v, 0, 0); }
static void fwake(volatile u32 *w, u32 n) { sys(SYS_futex, (s64)w, FUTEX_WAKE_PRIVATE, n, 0, 0); }

// A futex mutex (Drepper's "futexes are tricky", mutex 2): 0 free, 1 locked,
// 2 locked with waiters.
static void lock(volatile u32 *m) {
    u32 c = 0;
    if (__atomic_compare_exchange_n(m, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(m, 2, __ATOMIC_ACQUIRE);
    while (c != 0) { fwait(m, 2); c = __atomic_exchange_n(m, 2, __ATOMIC_ACQUIRE); }
}
static void unlock(volatile u32 *m) {
    if (__atomic_fetch_sub(m, 1, __ATOMIC_RELEASE) != 1) {
        __atomic_store_n(m, 0, __ATOMIC_RELEASE);
        fwake(m, 1);
    }
}

// Thread start: clone with a stack of our own; the child calls fn(arg) and
// exits the thread.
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
        "mov x8, #93\n\t"          /* exit: this thread only */
        "svc #0\n\t"
        "1:"
        : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x9), "r"(x10)
        : "memory", "x30");
    return x0;
}

#define QCAP 4096u
#define NB 32
struct pool {
    volatile u32 mu, nonempty, nonfull, pad;
    volatile u64 head, tail;                 /* under mu */
    u64 q[QCAP];                             /* submission time of each job */
    u64 per_producer, work_ns;
    volatile u32 done_threads;
    volatile u32 finished;                   /* futex: producers all done */
};
struct wstat { u64 jobs, lat_sum, hist[NB]; } __attribute__((aligned(128)));
static struct pool *P;
static struct wstat *W;

static void spin(u64 ns) { u64 end = now_ns() + ns; while (now_ns() < end) { } }

static void producer(void *arg) {
    (void)arg;
    for (u64 i = 0; i < P->per_producer; i++) {
        lock(&P->mu);
        while (P->tail - P->head == QCAP) {
            u32 seq = P->nonfull;
            unlock(&P->mu);
            fwait(&P->nonfull, seq);
            lock(&P->mu);
        }
        P->q[P->tail % QCAP] = now_ns();
        P->tail++;
        __atomic_add_fetch(&P->nonempty, 1, __ATOMIC_RELEASE);
        unlock(&P->mu);
        fwake(&P->nonempty, 1);
    }
    __atomic_add_fetch(&P->done_threads, 1, __ATOMIC_ACQ_REL);
    fwake(&P->done_threads, 1);              /* main waits on the count */
}

static void worker(void *arg) {
    struct wstat *st = (struct wstat *)arg;
    for (;;) {
        lock(&P->mu);
        while (P->head == P->tail) {
            if (__atomic_load_n(&P->finished, __ATOMIC_ACQUIRE)) { unlock(&P->mu); goto out; }
            u32 seq = P->nonempty;
            unlock(&P->mu);
            fwait(&P->nonempty, seq);
            lock(&P->mu);
        }
        u64 t = P->q[P->head % QCAP];
        P->head++;
        __atomic_add_fetch(&P->nonfull, 1, __ATOMIC_RELEASE);
        unlock(&P->mu);
        fwake(&P->nonfull, 1);
        u64 lat = now_ns() - t;
        st->jobs++; st->lat_sum += lat;
        int b = 0; while (b < NB - 1 && (1ull << b) < lat) b++;
        st->hist[b]++;
        if (P->work_ns) spin(P->work_ns);
    }
out:
    __atomic_add_fetch(&P->done_threads, 1, __ATOMIC_ACQ_REL);
    fwake(&P->done_threads, 1);
}

__attribute__((used)) static void main2(u64 *sp) {
    s64 argc = (s64)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc < 5) { put("usage: tpool <workers> <producers> <jobs> <work-us>\n"); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
    u64 nw = atou(argv[1]), np = atou(argv[2]), jobs = atou(argv[3]), work = atou(argv[4]) * 1000;
    P = map(sizeof(struct pool));
    W = map(sizeof(struct wstat) * (nw ? nw : 1));
    P->per_producer = jobs / np; P->work_ns = work;
    char *stacks = map((nw + np) * 65536);
    u64 t0 = now_ns();
    for (u64 i = 0; i < nw; i++) spawn(worker, &W[i], stacks + (i + 1) * 65536);
    for (u64 i = 0; i < np; i++) spawn(producer, 0, stacks + (nw + i + 1) * 65536);
    while (__atomic_load_n(&P->done_threads, __ATOMIC_ACQUIRE) < np) { u32 d = P->done_threads; if (d < np) fwait(&P->done_threads, d); }
    // All submitted: let the workers drain the queue and leave.
    for (;;) {
        lock(&P->mu);
        int empty = P->head == P->tail;
        if (empty) __atomic_store_n(&P->finished, 1, __ATOMIC_RELEASE);
        unlock(&P->mu);
        if (empty) break;
        spin(20000);
    }
    __atomic_add_fetch(&P->nonempty, 1, __ATOMIC_RELEASE);
    fwake(&P->nonempty, 0x7fffffff);
    while (__atomic_load_n(&P->done_threads, __ATOMIC_ACQUIRE) < np + nw) spin(10000);
    u64 t1 = now_ns();
    u64 total = 0, sum = 0, hist[NB] = {0};
    for (u64 i = 0; i < nw; i++) {
        total += W[i].jobs; sum += W[i].lat_sum;
        for (int b = 0; b < NB; b++) hist[b] += W[i].hist[b];
    }
    u64 p50 = 0, p99 = 0, acc = 0;
    for (int b = 0; b < NB; b++) {
        acc += hist[b];
        if (!p50 && acc * 2 >= total) p50 = 1ull << b;
        if (!p99 && acc * 100 >= total * 99) p99 = 1ull << b;
    }
    put("tpool workers="); put_u(nw); put(" producers="); put_u(np); put(" jobs="); put_u(total);
    put(" work_us="); put_u(work / 1000);
    put(" jobs_per_s="); put_u(total * 1000000000u / (t1 - t0));
    put(" lat_mean_ns="); put_u(total ? sum / total : 0);
    put(" lat_p50_ns<="); put_u(p50); put(" lat_p99_ns<="); put_u(p99); put("\n");
    sys(SYS_exit_group, 0, 0, 0, 0, 0);
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tbl main2\n");
