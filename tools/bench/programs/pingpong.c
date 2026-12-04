// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// pingpong: strict pipe ping-pong between process pairs, for comparing the
// cost of blocking and waking under nemoOS and native Linux.
//
//   pingpong <pairs> <round-trips> [s]
//
// With "s" each pair uses one AF_UNIX stream socketpair instead of two pipes,
// the transport hackbench uses without -pipe.
// Each pair passes one byte back and forth over two pipes, so every round
// trip blocks and wakes each side once. Prints the elapsed wall time in
// microseconds. Built like /init: static, no libc, raw syscalls.
typedef unsigned long u64;
typedef long s64;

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
#define SYS_socketpair 199
#define SYS_read 63
#define SYS_write 64
#define SYS_exit_group 94
#define SYS_clock_gettime 113
#define SYS_clone 220
#define SYS_wait4 260
#define SIGCHLD 17

static u64 now_us(void) {
    s64 ts[2];
    sys(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (s64)ts, 0, 0, 0);
    return (u64)ts[0] * 1000000u + (u64)ts[1] / 1000u;
}

static void put(const char *s) {
    u64 n = 0;
    while (s[n]) n++;
    sys(SYS_write, 1, (s64)s, (s64)n, 0, 0);
}

static void put_u(u64 v) {
    char b[24];
    int i = 23;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    put(b + i);
}

static u64 atou(const char *s) {
    u64 v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (u64)(*s++ - '0');
    return v;
}

// A transfer that is not one byte is a broken kernel, not a result: a read
// failing at once with -EFAULT made a round trip look three times cheaper.
static void check(s64 r, const char *what) {
    if (r == 1) return;
    put("pingpong: "); put(what); put(" returned ");
    if (r < 0) { put("-"); put_u((u64)-r); } else put_u((u64)r);
    put("\n");
    sys(SYS_exit_group, 1, 0, 0, 0, 0);
}

static int use_socket;

static void pair(u64 trips) {
    int ab[2], ba[2];
    char c = 'x';
    if (use_socket) {
        int sv[2];
        if (sys(SYS_socketpair, 1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0, (s64)sv, 0)) {
            put("pingpong: socketpair failed\n");
            sys(SYS_exit_group, 1, 0, 0, 0, 0);
        }
        // Parent writes and reads sv[0]; child reads and writes sv[1].
        ab[0] = sv[1]; ab[1] = sv[0]; ba[0] = sv[0]; ba[1] = sv[1];
    } else {
        sys(SYS_pipe2, (s64)ab, 0, 0, 0, 0);
        sys(SYS_pipe2, (s64)ba, 0, 0, 0, 0);
    }
    if (sys(SYS_clone, SIGCHLD, 0, 0, 0, 0) == 0) {
        for (u64 i = 0; i < trips; i++) {
            check(sys(SYS_read, ab[0], (s64)&c, 1, 0, 0), "child read");
            check(sys(SYS_write, ba[1], (s64)&c, 1, 0, 0), "child write");
        }
        sys(SYS_exit_group, 0, 0, 0, 0, 0);
    }
    for (u64 i = 0; i < trips; i++) {
        check(sys(SYS_write, ab[1], (s64)&c, 1, 0, 0), "parent write");
        check(sys(SYS_read, ba[0], (s64)&c, 1, 0, 0), "parent read");
    }
    sys(SYS_wait4, -1, 0, 0, 0, 0);
}

__attribute__((used)) static void main2(u64 *sp) {
    s64 argc = (s64)sp[0];
    char **argv = (char **)(sp + 1);
    u64 pairs = argc > 1 ? atou(argv[1]) : 1;
    u64 trips = argc > 2 ? atou(argv[2]) : 100000;
    use_socket = argc > 3 && argv[3][0] == 's';
    u64 t0 = now_us();
    for (u64 p = 0; p < pairs; p++)
        if (sys(SYS_clone, SIGCHLD, 0, 0, 0, 0) == 0) {
            pair(trips);
            sys(SYS_exit_group, 0, 0, 0, 0, 0);
        }
    for (u64 p = 0; p < pairs; p++) sys(SYS_wait4, -1, 0, 0, 0, 0);
    u64 t1 = now_us();
    put(use_socket ? "sockpong pairs=" : "pingpong pairs="); put_u(pairs); put(" trips="); put_u(trips);
    put(" us="); put_u(t1 - t0); put("\n");
    sys(SYS_exit_group, 0, 0, 0, 0, 0);
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tbl main2\n");
