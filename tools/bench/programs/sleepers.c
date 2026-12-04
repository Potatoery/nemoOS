// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// sleepers: what a blocked thread costs the kernel, and what a thread's
// life costs it, for comparing nemoOS with native Linux.
//
//   sleepers <threads> <spawns>
//
// Creates <threads> threads of one process, each blocking in FUTEX_WAIT,
// and reports the kernel memory they hold while blocked (KernelStack, Slab
// and PageTables from /proc/meminfo, per thread) and the time to create
// them. Then wakes them all and times until every one has exited. Last,
// creates and reaps <spawns> threads one at a time, each exiting at once:
// the cost of a thread's whole life. Raise kernel.pid_max and
// kernel.threads-max first for large counts.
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
#define SYS_openat 56
#define SYS_close 57
#define SYS_read 63
#define SYS_write 64
#define SYS_exit_group 94
#define SYS_futex 98
#define SYS_nanosleep 101
#define SYS_clock_gettime 113
#define SYS_mmap 222
#define FUTEX_WAIT 0
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#define STACK 8192u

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
static void put_kv(const char *k, u64 v) { put(" "); put(k); put("="); put_u(v); }
static u64 atou(const char *s) { u64 v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (u64)(*s++ - '0'); return v; }
static void die(const char *s) { put("sleepers: "); put(s); put("\n"); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
static void *map(u64 bytes) {
    s64 p = sys(SYS_mmap, 0, (s64)bytes, 3, 0x22 /* PRIVATE|ANON */, -1);
    if (p < 0 && p > -4096) die("mmap");
    return (void *)p;
}
static void pause_ms(u64 ms) {
    s64 ts[2] = { (s64)(ms / 1000), (s64)(ms % 1000) * 1000000 };
    sys(SYS_nanosleep, (s64)ts, 0, 0, 0, 0);
}

// The /proc/meminfo field `name` in kB.
static u64 meminfo(const char *name) {
    static char buf[8192];
    s64 fd = sys(SYS_openat, -100, (s64)"/proc/meminfo", 0, 0, 0);
    if (fd < 0) die("open /proc/meminfo");
    s64 n = sys(SYS_read, fd, (s64)buf, sizeof(buf) - 1, 0, 0);
    sys(SYS_close, fd, 0, 0, 0, 0);
    if (n <= 0) die("read /proc/meminfo");
    buf[n] = 0;
    for (char *p = buf; *p; ) {
        const char *k = name; char *q = p;
        while (*k && *q == *k) { q++; k++; }
        if (!*k && *q == ':') { while (*q == ':' || *q == ' ') q++; return atou(q); }
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    die("no meminfo field");
    return 0;
}

// A thread of this process on its own stack, calling fn(arg) and exiting.
// The kernel clears *ctid and wakes it when the thread is gone
// (CLONE_CHILD_CLEARTID), which is how it is reaped.
static s64 spawn(void (*fn)(void *), void *arg, void *stack_top, volatile u32 *ctid) {
    register s64 x8 __asm__("x8") = 220;                                  /* clone */
    register s64 x0 __asm__("x0") = 0x00210f00;  /* VM|FS|FILES|SIGHAND|THREAD|SYSVSEM|CHILD_CLEARTID */
    register s64 x1 __asm__("x1") = (s64)stack_top;
    register s64 x2 __asm__("x2") = 0, x3 __asm__("x3") = 0;
    register s64 x4 __asm__("x4") = (s64)ctid;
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
static void reap(volatile u32 *ctid) {
    u32 v;
    while ((v = __atomic_load_n(ctid, __ATOMIC_ACQUIRE)) != 0)
        sys(SYS_futex, (s64)ctid, FUTEX_WAIT, v, 0, 0);
}

static volatile u32 gate, ready;

static void sleeper(void *arg) {
    (void)arg;
    __atomic_add_fetch(&ready, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&gate, __ATOMIC_ACQUIRE) == 0)
        sys(SYS_futex, (s64)&gate, FUTEX_WAIT_PRIVATE, 0, 0, 0);
}
static void nothing(void *arg) { (void)arg; }

__attribute__((used)) static void main2(u64 *sp) {
    s64 argc = (s64)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc < 3) die("usage: sleepers <threads> <spawns>");
    u64 n = atou(argv[1]), spawns = atou(argv[2]);
    char *stacks = map((n + 1) * STACK);
    volatile u32 *ctid = map((n + 1) * sizeof(u32));
    pause_ms(200);
    u64 ks0 = meminfo("KernelStack"), sl0 = meminfo("Slab"), pt0 = meminfo("PageTables");

    u64 t0 = now_ns();
    for (u64 i = 0; i < n; i++) {
        ctid[i] = 1;
        if (spawn(sleeper, 0, stacks + (i + 1) * STACK, &ctid[i]) < 0) die("clone");
    }
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) < n) pause_ms(1);
    u64 t1 = now_ns();
    pause_ms(500);              /* every one of them in FUTEX_WAIT */
    u64 ks1 = meminfo("KernelStack"), sl1 = meminfo("Slab"), pt1 = meminfo("PageTables");

    u64 t2 = now_ns();
    __atomic_store_n(&gate, 1, __ATOMIC_RELEASE);
    sys(SYS_futex, (s64)&gate, FUTEX_WAKE_PRIVATE, 0x7fffffff, 0, 0);
    for (u64 i = 0; i < n; i++) reap(&ctid[i]);
    u64 t3 = now_ns();

    u64 t4 = now_ns();
    for (u64 i = 0; i < spawns; i++) {
        ctid[n] = 1;
        if (spawn(nothing, 0, stacks + (n + 1) * STACK, &ctid[n]) < 0) die("clone");
        reap(&ctid[n]);
    }
    u64 t5 = now_ns();

    put("sleepers threads="); put_u(n);
    put_kv("kstack_bytes_per", n ? (ks1 - ks0) * 1024 / n : 0);
    put_kv("slab_bytes_per", n && sl1 > sl0 ? (sl1 - sl0) * 1024 / n : 0);
    put_kv("pgtbl_bytes_per", n && pt1 > pt0 ? (pt1 - pt0) * 1024 / n : 0);
    put_kv("create_ns_per", n ? (t1 - t0) / n : 0);
    put_kv("wake_exit_ns_per", n ? (t3 - t2) / n : 0);
    put_kv("spawns", spawns);
    put_kv("life_ns_per", spawns ? (t5 - t4) / spawns : 0);
    put("\n");
    sys(SYS_exit_group, 0, 0, 0, 0, 0);
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tbl main2\n");
