// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// syscall_cost: the cost of a syscall and nothing else.
//
//   syscall_cost <iterations>
//
// Each iteration is getppid(), which does almost no work in the kernel, so
// what is measured is the way into the kernel and back. Prints the elapsed
// time in microseconds. Static, no libc, built like /init.
typedef unsigned long u64;
typedef long s64;

static s64 sys(s64 n, s64 a, s64 b, s64 c) {
    register s64 x8 __asm__("x8") = n;
    register s64 x0 __asm__("x0") = a;
    register s64 x1 __asm__("x1") = b;
    register s64 x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
#define SYS_write 64
#define SYS_exit_group 94
#define SYS_clock_gettime 113
#define SYS_getppid 173

static u64 now_us(void) {
    s64 ts[2];
    sys(SYS_clock_gettime, 1, (s64)ts, 0);
    return (u64)ts[0] * 1000000u + (u64)ts[1] / 1000u;
}
static void put(const char *s) {
    u64 n = 0;
    while (s[n]) n++;
    sys(SYS_write, 1, (s64)s, (s64)n);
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

__attribute__((used)) static void main2(u64 *sp) {
    s64 argc = (s64)sp[0];
    char **argv = (char **)(sp + 1);
    u64 n = argc > 1 ? atou(argv[1]) : 1000000;
    u64 t0 = now_us();
    for (u64 i = 0; i < n; i++) sys(SYS_getppid, 0, 0, 0);
    u64 t1 = now_us();
    put("syscall_cost n="); put_u(n); put(" us="); put_u(t1 - t0); put("\n");
    sys(SYS_exit_group, 0, 0, 0);
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tbl main2\n");
