// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// fpsimd_state_check: whether user FP/SIMD registers survive system calls, switches
// and moves between cores.
//
//   fpsimd_state_check <thread-pairs> <iterations>
//
// Every thread fills v0..v31 with values of its own and of the iteration,
// makes a system call with them live -- getpid, sched_yield, or a futex
// wait or wake shared with its pair, so that it blocks, is woken and may
// resume on another core -- and reads them back in the same asm block.
// Prints the number of mismatching registers; 0 is the only right answer.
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
#define SYS_sched_yield 124
#define SYS_getpid 172
#define SYS_mmap 222
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129

static void put(const char *s) { u64 n = 0; while (s[n]) n++; sys(SYS_write, 1, (s64)s, (s64)n, 0, 0); }
static void put_u(u64 v) {
    char b[24]; int i = 23; b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    put(b + i);
}
static u64 atou(const char *s) { u64 v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (u64)(*s++ - '0'); return v; }
static void *map(u64 bytes) {
    s64 p = sys(SYS_mmap, 0, (s64)bytes, 3, 0x22 /* PRIVATE|ANON */, -1);
    if (p < 0 && p > -4096) { put("fpsimd_state_check: mmap\n"); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
    return (void *)p;
}

// Load v0..v31 from in, make syscall nr(a0, a1, a2), store them to out.
static void fp_across(const u64 *in, u64 *out, s64 nr, s64 a0, s64 a1, s64 a2, s64 a3) {
    register s64 x8 __asm__("x8") = nr;
    register s64 x0 __asm__("x0") = a0;
    register s64 x1 __asm__("x1") = a1;
    register s64 x2 __asm__("x2") = a2;
    register s64 x3 __asm__("x3") = a3;
    register const u64 *x9 __asm__("x9") = in;
    register u64 *x10 __asm__("x10") = out;
    __asm__ volatile(
        "ld1 {v0.2d-v3.2d}, [x9], #64\n\t"
        "ld1 {v4.2d-v7.2d}, [x9], #64\n\t"
        "ld1 {v8.2d-v11.2d}, [x9], #64\n\t"
        "ld1 {v12.2d-v15.2d}, [x9], #64\n\t"
        "ld1 {v16.2d-v19.2d}, [x9], #64\n\t"
        "ld1 {v20.2d-v23.2d}, [x9], #64\n\t"
        "ld1 {v24.2d-v27.2d}, [x9], #64\n\t"
        "ld1 {v28.2d-v31.2d}, [x9], #64\n\t"
        "svc #0\n\t"
        "st1 {v0.2d-v3.2d}, [x10], #64\n\t"
        "st1 {v4.2d-v7.2d}, [x10], #64\n\t"
        "st1 {v8.2d-v11.2d}, [x10], #64\n\t"
        "st1 {v12.2d-v15.2d}, [x10], #64\n\t"
        "st1 {v16.2d-v19.2d}, [x10], #64\n\t"
        "st1 {v20.2d-v23.2d}, [x10], #64\n\t"
        "st1 {v24.2d-v27.2d}, [x10], #64\n\t"
        "st1 {v28.2d-v31.2d}, [x10], #64\n\t"
        : "+r"(x0), "+r"(x9), "+r"(x10)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3)
        : "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9",
          "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19",
          "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29",
          "v30", "v31");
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

struct pair { volatile u32 turn, pad[31]; };
struct thread { u64 id, iters, bad; struct pair *pair; u32 side; volatile u32 *done; } __attribute__((aligned(128)));

static void run(void *arg) {
    struct thread *t = (struct thread *)arg;
    u64 in[64] __attribute__((aligned(16))), out[64] __attribute__((aligned(16)));
    for (u64 k = 0; k < t->iters; k++) {
        for (int j = 0; j < 64; j++) in[j] = (t->id << 48) ^ (k << 8) ^ (u64)j ^ 0x5a5a000000000000ull;
        switch (k % 3) {
        case 0: fp_across(in, out, SYS_getpid, 0, 0, 0, 0); break;
        case 1: fp_across(in, out, SYS_sched_yield, 0, 0, 0, 0); break;
        default: {
            // Take turns with the pair: wait while it is the other's turn.
            struct pair *p = t->pair;
            u32 v = p->turn;
            // Bounded, as the pair may already have finished.
            static const s64 limit[2] = { 0, 2000000 };
            if ((v & 1) != t->side)
                fp_across(in, out, SYS_futex, (s64)&p->turn, FUTEX_WAIT_PRIVATE, v, (s64)limit);
            else {
                __atomic_add_fetch(&p->turn, 1, __ATOMIC_RELEASE);
                fp_across(in, out, SYS_futex, (s64)&p->turn, FUTEX_WAKE_PRIVATE, 1, 0);
            }
        }
        }
        for (int j = 0; j < 64; j++) if (out[j] != in[j]) t->bad++;
    }
    __atomic_add_fetch(t->done, 1, __ATOMIC_RELEASE);
    sys(SYS_futex, (s64)t->done, FUTEX_WAKE_PRIVATE, 1, 0, 0);
}

__attribute__((used)) static void main2(u64 *sp) {
    s64 argc = (s64)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc < 3) { put("usage: fpsimd_state_check <thread-pairs> <iterations>\n"); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
    u64 np = atou(argv[1]), iters = atou(argv[2]), n = 2 * np;
    struct thread *th = map(sizeof(struct thread) * n);
    struct pair *pairs = map(sizeof(struct pair) * np);
    volatile u32 *done = map(4096);
    char *stacks = map(n * 65536);
    for (u64 i = 0; i < n; i++) {
        th[i].id = i + 1; th[i].iters = iters; th[i].bad = 0;
        th[i].pair = &pairs[i / 2]; th[i].side = (u32)(i & 1); th[i].done = done;
        spawn(run, &th[i], stacks + (i + 1) * 65536);
    }
    for (;;) {
        u32 d = *done;
        if (d >= n) break;
        sys(SYS_futex, (s64)done, FUTEX_WAIT_PRIVATE, d, 0, 0);
    }
    u64 bad = 0;
    for (u64 i = 0; i < n; i++) bad += th[i].bad;
    put("fpsimd_state_check threads="); put_u(n); put(" iterations="); put_u(iters);
    put(" bad_registers="); put_u(bad); put("\n");
    sys(SYS_exit_group, bad ? 1 : 0, 0, 0, 0, 0);
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tbl main2\n");
