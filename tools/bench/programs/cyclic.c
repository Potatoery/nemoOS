// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// cyclic: timer wake-up latency, the measurement cyclictest (rt-tests) makes,
// which embedded and real-time Linux are judged by.
//
//   cyclic <threads> <interval-us> <loops> <prio> <load> <kind>
//
// Each measuring thread is pinned to one CPU, runs SCHED_FIFO at prio (0 is
// SCHED_OTHER), and sleeps with clock_nanosleep(TIMER_ABSTIME) to the next
// period; the sample is how late it ran. The load runs beside it: kind 0 is
// <load> threads spinning in EL0, 1 is <load> threads calling getppid, and 2
// is <load> pairs of threads passing a byte through two pipes (blocks, wakes
// and switches, the load cyclictest is usually run under). Prints the
// distribution in nanoseconds: 1 us buckets below 2 ms and doubling above,
// so a percentile is its bucket's upper bound; min and max are exact.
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
#define SYS_pipe2 59
#define SYS_read 63
#define SYS_write 64
#define SYS_exit_group 94
#define SYS_futex 98
#define SYS_clock_gettime 113
#define SYS_clock_nanosleep 115
#define SYS_sched_setscheduler 119
#define SYS_sched_setaffinity 122
#define SYS_sched_getaffinity 123
#define SYS_getppid 173
#define SYS_gettid 178
#define SYS_mmap 222
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#define SYS_clone 220
#define CLOCK_MONOTONIC 1
#define TIMER_ABSTIME 1
#define SCHED_FIFO 1
#define EINTR 4
#define PROT_RW 3
#define MAP_PRIVATE_ANON 0x22
#define CLONE_THREAD_FLAGS 0x00010f00  /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM */

// The compiler may turn a zeroing loop into a call.
void *memset(void *d, int c, unsigned long n) {
    volatile unsigned char *p = d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

static u64 now_ns(void) {
    s64 ts[2];
    sys(SYS_clock_gettime, CLOCK_MONOTONIC, (s64)ts, 0, 0, 0);
    return (u64)ts[0] * 1000000000u + (u64)ts[1];
}
static void put(const char *s) { u64 n = 0; while (s[n]) n++; sys(SYS_write, 1, (s64)s, (s64)n, 0, 0); }
static void put_u(u64 v) {
    char b[24]; int i = 23; b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    put(b + i);
}
static void die(const char *s) { put(s); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
static u64 atou(const char *s) { u64 v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (u64)(*s++ - '0'); return v; }
static void *map(u64 bytes) {
    s64 p = sys(SYS_mmap, 0, (s64)bytes, PROT_RW, MAP_PRIVATE_ANON, -1);
    if (p < 0 && p > -4096) die("cyclic: mmap\n");
    return (void *)p;
}
static s64 spawn(void (*fn)(void *), void *arg, void *stack_top) {
    register s64 x8 __asm__("x8") = SYS_clone;
    register s64 x0 __asm__("x0") = CLONE_THREAD_FLAGS;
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

// 1 us buckets below 2 ms, doubling above.
#define LINEAR 2000
#define LOG 16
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

struct meter {
    u64 cpu, interval_ns, loops, prio;
    volatile u32 *done;
    u64 min, max, sum;
    u32 hist[NB];
} __attribute__((aligned(128)));

static void pin(u64 cpu) {
    u64 mask[16] = {0};
    mask[cpu / 64] = 1ul << (cpu % 64);
    sys(SYS_sched_setaffinity, 0, sizeof(mask), (s64)mask, 0, 0);
}

static void meter(void *arg) {
    struct meter *m = (struct meter *)arg;
    pin(m->cpu);
    if (m->prio) {
        s64 param = (s64)m->prio;
        if (sys(SYS_sched_setscheduler, sys(SYS_gettid, 0, 0, 0, 0, 0), SCHED_FIFO,
                (s64)&param, 0, 0) < 0)
            die("cyclic: sched_setscheduler\n");
    }
    m->min = ~0ul;
    u64 next = now_ns() + m->interval_ns;
    for (u64 i = 0; i < m->loops; i++) {
        s64 ts[2] = { (s64)(next / 1000000000u), (s64)(next % 1000000000u) };
        while (sys(SYS_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, (s64)ts, 0, 0) == -EINTR) ;
        u64 t = now_ns(), lat = t > next ? t - next : 0;
        if (lat < m->min) m->min = lat;
        if (lat > m->max) m->max = lat;
        m->sum += lat;
        m->hist[bucket(lat)]++;
        next += m->interval_ns;
        while (next <= t) next += m->interval_ns;
    }
    __atomic_add_fetch(m->done, 1, __ATOMIC_RELEASE);
    sys(SYS_futex, (s64)m->done, FUTEX_WAKE_PRIVATE, 1, 0, 0);
}

static volatile u32 stop_load;
static void spin_user(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&stop_load, __ATOMIC_RELAXED)) ;
}
static void spin_syscall(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&stop_load, __ATOMIC_RELAXED)) sys(SYS_getppid, 0, 0, 0, 0, 0);
}
struct pair_ends { int ab[2], ba[2]; };
static void pipe_ping(void *arg) {
    struct pair_ends *p = (struct pair_ends *)arg;
    char c = 0;
    while (!__atomic_load_n(&stop_load, __ATOMIC_RELAXED)) {
        sys(SYS_write, p->ab[1], (s64)&c, 1, 0, 0);
        sys(SYS_read, p->ba[0], (s64)&c, 1, 0, 0);
    }
}
static void pipe_pong(void *arg) {
    struct pair_ends *p = (struct pair_ends *)arg;
    char c = 0;
    while (!__atomic_load_n(&stop_load, __ATOMIC_RELAXED)) {
        sys(SYS_read, p->ab[0], (s64)&c, 1, 0, 0);
        sys(SYS_write, p->ba[1], (s64)&c, 1, 0, 0);
    }
}

static u64 allowed_cpus(u64 *cpus, u64 max) {
    u64 mask[16] = {0}, n = 0;
    if (sys(SYS_sched_getaffinity, 0, sizeof(mask), (s64)mask, 0, 0) < 0) die("cyclic: getaffinity\n");
    for (u64 c = 0; c < 1024 && n < max; c++)
        if (mask[c / 64] >> (c % 64) & 1) cpus[n++] = c;
    return n;
}

__attribute__((used)) static void main2(u64 *sp) {
    s64 argc = (s64)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc < 7) die("usage: cyclic <threads> <interval-us> <loops> <prio> <load> <kind>\n");
    u64 nt = atou(argv[1]), interval = atou(argv[2]), loops = atou(argv[3]);
    u64 prio = atou(argv[4]), load = atou(argv[5]), kind = atou(argv[6]);
    u64 cpus[64];
    u64 ncpu = allowed_cpus(cpus, 64);
    struct meter *meters = map(sizeof(struct meter) * nt);
    volatile u32 *done = map(4096);
    u64 nload = kind == 2 ? 2 * load : load;
    char *stacks = map((nt + nload) * 65536);
    struct pair_ends *pairs = kind == 2 ? map(sizeof(struct pair_ends) * load) : 0;
    u64 k = 0;
    for (u64 i = 0; i < load; i++) {
        if (kind == 0) spawn(spin_user, 0, stacks + (++k) * 65536);
        else if (kind == 1) spawn(spin_syscall, 0, stacks + (++k) * 65536);
        else {
            if (sys(SYS_pipe2, (s64)pairs[i].ab, 0, 0, 0, 0) < 0 ||
                sys(SYS_pipe2, (s64)pairs[i].ba, 0, 0, 0, 0) < 0) die("cyclic: pipe2\n");
            spawn(pipe_ping, &pairs[i], stacks + (++k) * 65536);
            spawn(pipe_pong, &pairs[i], stacks + (++k) * 65536);
        }
    }
    for (u64 i = 0; i < nt; i++) {
        meters[i].cpu = cpus[i % ncpu]; meters[i].interval_ns = interval * 1000;
        meters[i].loops = loops; meters[i].prio = prio; meters[i].done = done;
        spawn(meter, &meters[i], stacks + (++k) * 65536);
    }
    for (;;) {
        u32 d = *done;
        if (d >= nt) break;
        sys(SYS_futex, (s64)done, FUTEX_WAIT_PRIVATE, d, 0, 0);
    }
    __atomic_store_n(&stop_load, 1, __ATOMIC_RELAXED);
    static u64 hist[NB];
    u64 total = 0, min = ~0ul, max = 0, sum = 0;
    for (u64 i = 0; i < nt; i++) {
        for (u32 b = 0; b < NB; b++) { hist[b] += meters[i].hist[b]; total += meters[i].hist[b]; }
        if (meters[i].min < min) min = meters[i].min;
        if (meters[i].max > max) max = meters[i].max;
        sum += meters[i].sum;
    }
    static const u64 per_ten_thousand[] = { 5000, 9900, 9990, 9999 };
    static const char *const qn[] = { "p50", "p99", "p99.9", "p99.99" };
    put("cyclic threads="); put_u(nt); put(" interval_us="); put_u(interval);
    put(" loops="); put_u(loops); put(" prio="); put_u(prio);
    put(" load="); put_u(load); put(" kind="); put_u(kind);
    put(" min_ns="); put_u(min); put(" avg_ns="); put_u(total ? sum / total : 0);
    for (u32 j = 0; j < 4; j++) {
        u64 want = (total * per_ten_thousand[j] + 9999) / 10000, acc = 0;
        u32 b = 0;
        for (; b < NB; b++) { acc += hist[b]; if (acc >= want) break; }
        put(" "); put(qn[j]); put("_ns<="); put_u(bucket_top_ns(b < NB ? b : NB - 1));
    }
    put(" max_ns="); put_u(max);
    for (u64 i = 0; i < nt; i++) { put(" cpu"); put_u(meters[i].cpu); put("_max="); put_u(meters[i].max); }
    put("\n");
    sys(SYS_exit_group, 0, 0, 0, 0, 0);
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tbl main2\n");
