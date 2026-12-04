// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// concur: workloads where most tasks wait, for judging the event loop
// against native Linux.
//
//   concur ring  <tasks> <tokens> <laps>
//       <tasks> processes in a ring of pipes; <tokens> bytes circulate, each
//       <laps> times round. Every hop is one wake-up and one block, and all
//       but <tokens> of the processes are asleep at any moment. Prints the
//       time per hop and hops per second.
//
//   concur futex <pairs> <round-trips>
//       Pairs of processes passing a turn through a futex word in shared
//       memory: a round trip is two wake-ups and two blocks, and nothing
//       else -- no file, no pipe buffer. Prints ns per round trip.
//
//   concur fan <waiters> <rounds>
//       One process wakes <waiters> blocked processes at once (FUTEX_WAKE of
//       all) and waits until every one has answered. Prints ns per round.
//
//   concur sleep <tasks> <sleep-us> <sleeps>
//       <tasks> processes each sleeping <sleep-us> microseconds <sleeps>
//       times: timer wake-ups. Prints the wake-ups per second achieved and
//       the mean time slept beyond what was asked (the wake-up latency).
//
//   concur epoll <clients> <conns> <rounds>
//       One server process holds <conns> AF_UNIX socketpair connections in
//       one epoll set; <clients> processes share the other ends and, each
//       round, write one byte on each of their connections and read the
//       echo. Prints requests per second.
//
// Static, no libc, raw syscalls, built like /init (tools/bench/programs/pingpong.c).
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
#define SYS_epoll_create1 20
#define SYS_epoll_ctl 21
#define SYS_epoll_pwait 22
#define SYS_close 57
#define SYS_futex 98
#define SYS_nanosleep 101
#define SYS_mmap 222
#define SYS_pipe2 59
#define SYS_read 63
#define SYS_write 64
#define SYS_exit_group 94
#define SYS_clock_gettime 113
#define SYS_getrlimit 163
#define SYS_setrlimit 164
#define SYS_socketpair 199
#define SYS_clone 220
#define SYS_wait4 260
#define SIGCHLD 17
#define AF_UNIX 1
#define SOCK_STREAM 1
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLLIN 0x001
#define RLIMIT_NOFILE 7

// Not packed on arm64 (only x86-64 packs it): 16 bytes, data at 8.
struct epoll_event { unsigned int events; u64 data; };

static u64 now_ns(void) {
    s64 ts[2];
    sys(SYS_clock_gettime, 1, (s64)ts, 0, 0, 0);
    return (u64)ts[0] * 1000000000u + (u64)ts[1];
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
static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static void die(const char *why) { put("concur: "); put(why); put("\n"); sys(SYS_exit_group, 1, 0, 0, 0, 0); }
static s64 fork_(void) { return sys(SYS_clone, SIGCHLD, 0, 0, 0, 0); }
static void exit_(int c) { sys(SYS_exit_group, c, 0, 0, 0, 0); }

// Enough descriptors for the epoll mode's two ends of every connection.
static void raise_nofile(void) {
    u64 rl[2];
    if (sys(SYS_getrlimit, RLIMIT_NOFILE, (s64)rl, 0, 0, 0) == 0) {
        rl[0] = rl[1];
        sys(SYS_setrlimit, RLIMIT_NOFILE, (s64)rl, 0, 0, 0);
    }
}

static void ring(u64 tasks, u64 tokens, u64 laps) {
    int first[2], cur[2], next[2];
    if (sys(SYS_pipe2, (s64)first, 0, 0, 0, 0)) die("pipe2");
    cur[0] = first[0];
    for (u64 i = 0; i < tasks; i++) {
        if (sys(SYS_pipe2, (s64)next, 0, 0, 0, 0)) die("pipe2");
        if (fork_() == 0) {
            // Hop i: read from the previous pipe, write to the next.
            sys(SYS_close, first[1], 0, 0, 0, 0);
            sys(SYS_close, next[0], 0, 0, 0, 0);
            char c;
            while (sys(SYS_read, cur[0], (s64)&c, 1, 0, 0) == 1)
                sys(SYS_write, next[1], (s64)&c, 1, 0, 0);
            exit_(0);
        }
        sys(SYS_close, cur[0], 0, 0, 0, 0);
        sys(SYS_close, next[1], 0, 0, 0, 0);
        cur[0] = next[0];
    }
    // The parent is the last hop: it reads what comes round and sends it on.
    char c = 'x';
    u64 t0 = now_ns();
    for (u64 k = 0; k < tokens; k++) sys(SYS_write, first[1], (s64)&c, 1, 0, 0);
    for (u64 got = 0; got < tokens * laps; got++) {
        if (sys(SYS_read, cur[0], (s64)&c, 1, 0, 0) != 1) die("ring broke");
        if (got + tokens < tokens * laps) sys(SYS_write, first[1], (s64)&c, 1, 0, 0);
    }
    u64 t1 = now_ns();
    sys(SYS_close, first[1], 0, 0, 0, 0);   // the ring unwinds from hop 0
    for (u64 i = 0; i < tasks; i++) sys(SYS_wait4, -1, 0, 0, 0, 0);
    u64 hops = tokens * laps * (tasks + 1);
    put("concur ring tasks="); put_u(tasks); put(" tokens="); put_u(tokens);
    put(" laps="); put_u(laps); put(" ns_per_hop="); put_u((t1 - t0) / hops);
    put(" hops_per_s="); put_u(hops * 1000000000u / (t1 - t0)); put("\n");
}

// Shared anonymous memory, inherited by fork: futex words and results.
static volatile int *shared(u64 bytes) {
    s64 p = sys(SYS_mmap, 0, (s64)bytes, 3 /* RW */, 0x21 /* SHARED|ANON */, -1);
    if (p < 0 && p > -4096) die("mmap");
    return (volatile int *)p;
}
// FUTEX_WAIT (0) and FUTEX_WAKE (1), not private: the words are shared
// between processes.
static void fwait(volatile int *w, int val) { sys(SYS_futex, (s64)w, 0, val, 0, 0); }
static void fwake(volatile int *w, int n) { sys(SYS_futex, (s64)w, 1, n, 0, 0); }

static void futex_pp(u64 pairs, u64 trips) {
    volatile int *turn = shared(4096);      // one word per pair, 64 bytes apart
    u64 t0 = now_ns();
    for (u64 p = 0; p < pairs; p++) {
        volatile int *w = turn + p * 16;
        *w = 0;
        for (int side = 0; side < 2; side++) {
            if (fork_() == 0) {
                // side 0 moves when the word is 0, side 1 when it is 1.
                for (u64 i = 0; i < trips; i++) {
                    while (__atomic_load_n(w, __ATOMIC_ACQUIRE) != side) fwait(w, !side);
                    __atomic_store_n(w, !side, __ATOMIC_RELEASE);
                    fwake(w, 1);
                }
                exit_(0);
            }
        }
    }
    for (u64 i = 0; i < pairs * 2; i++) sys(SYS_wait4, -1, 0, 0, 0, 0);
    u64 t1 = now_ns();
    put("concur futex pairs="); put_u(pairs); put(" trips="); put_u(trips);
    put(" ns_per_trip="); put_u((t1 - t0) / trips);
    put(" trips_per_s="); put_u(pairs * trips * 1000000000u / (t1 - t0)); put("\n");
}

static void fan(u64 waiters, u64 rounds) {
    volatile int *m = shared(4096);
    volatile int *gen = m, *acks = m + 16;
    *gen = 0; *acks = 0;
    for (u64 k = 0; k < waiters; k++) {
        if (fork_() == 0) {
            for (u64 r = 1; r <= rounds; r++) {
                while ((u64)__atomic_load_n(gen, __ATOMIC_ACQUIRE) < r) fwait(gen, (int)(r - 1));
                if ((u64)__atomic_add_fetch(acks, 1, __ATOMIC_ACQ_REL) == waiters * r) fwake(acks, 1);
            }
            exit_(0);
        }
    }
    u64 t0 = now_ns();
    for (u64 r = 1; r <= rounds; r++) {
        __atomic_store_n(gen, (int)r, __ATOMIC_RELEASE);
        fwake(gen, 0x7fffffff);
        int a;
        while ((u64)(a = __atomic_load_n(acks, __ATOMIC_ACQUIRE)) < waiters * r) fwait(acks, a);
    }
    u64 t1 = now_ns();
    for (u64 k = 0; k < waiters; k++) sys(SYS_wait4, -1, 0, 0, 0, 0);
    put("concur fan waiters="); put_u(waiters); put(" rounds="); put_u(rounds);
    put(" ns_per_round="); put_u((t1 - t0) / rounds); put("\n");
}

static void sleepers(u64 tasks, u64 us, u64 sleeps) {
    volatile u64 *over = (volatile u64 *)shared(tasks * 8 + 4096);
    u64 t0 = now_ns();
    for (u64 k = 0; k < tasks; k++) {
        if (fork_() == 0) {
            s64 req[2] = { 0, (s64)(us * 1000) };
            u64 extra = 0;
            for (u64 i = 0; i < sleeps; i++) {
                u64 a = now_ns();
                sys(SYS_nanosleep, (s64)req, 0, 0, 0, 0);
                u64 d = now_ns() - a;
                extra += d > us * 1000 ? d - us * 1000 : 0;
            }
            over[k] = extra;
            exit_(0);
        }
    }
    for (u64 k = 0; k < tasks; k++) sys(SYS_wait4, -1, 0, 0, 0, 0);
    u64 t1 = now_ns(), sum = 0;
    for (u64 k = 0; k < tasks; k++) sum += over[k];
    put("concur sleep tasks="); put_u(tasks); put(" us="); put_u(us); put(" sleeps="); put_u(sleeps);
    put(" wakeups_per_s="); put_u(tasks * sleeps * 1000000000u / (t1 - t0));
    put(" mean_oversleep_ns="); put_u(sum / (tasks * sleeps)); put("\n");
}

static void epoll_bench(u64 clients, u64 conns, u64 rounds) {
    enum { MAXC = 16384 };
    static int srv[MAXC], cli[MAXC];
    if (conns > MAXC) die("too many connections");
    raise_nofile();
    for (u64 i = 0; i < conns; i++) {
        int sv[2];
        if (sys(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, (s64)sv, 0)) die("socketpair (descriptor limit?)");
        srv[i] = sv[0];
        cli[i] = sv[1];
    }
    u64 t0 = now_ns();
    for (u64 c = 0; c < clients; c++) {
        if (fork_() == 0) {
            u64 lo = conns * c / clients, hi = conns * (c + 1) / clients;
            for (u64 i = 0; i < conns; i++) {
                sys(SYS_close, srv[i], 0, 0, 0, 0);
                if (i < lo || i >= hi) sys(SYS_close, cli[i], 0, 0, 0, 0);
            }
            char b = 'q';
            for (u64 r = 0; r < rounds; r++) {
                for (u64 i = lo; i < hi; i++) sys(SYS_write, cli[i], (s64)&b, 1, 0, 0);
                for (u64 i = lo; i < hi; i++)
                    if (sys(SYS_read, cli[i], (s64)&b, 1, 0, 0) != 1) die("client read");
            }
            exit_(0);
        }
    }
    for (u64 i = 0; i < conns; i++) sys(SYS_close, cli[i], 0, 0, 0, 0);
    int ep = (int)sys(SYS_epoll_create1, 0, 0, 0, 0, 0);
    if (ep < 0) die("epoll_create1");
    for (u64 i = 0; i < conns; i++) {
        struct epoll_event ev = { EPOLLIN, i };
        if (sys(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, srv[i], (s64)&ev, 0)) die("epoll_ctl");
    }
    static struct epoll_event evs[256];
    static char buf[256];
    u64 open = conns, requests = 0;
    while (open) {
        s64 n = sys(SYS_epoll_pwait, ep, (s64)evs, 256, -1, 0);
        if (n < 0) die("epoll_pwait");
        for (s64 k = 0; k < n; k++) {
            u64 i = evs[k].data;
            s64 got = sys(SYS_read, srv[i], (s64)buf, sizeof buf, 0, 0);
            if (got <= 0) {
                sys(SYS_epoll_ctl, ep, EPOLL_CTL_DEL, srv[i], 0, 0);
                sys(SYS_close, srv[i], 0, 0, 0, 0);
                open--;
                continue;
            }
            requests += (u64)got;
            sys(SYS_write, srv[i], (s64)buf, got, 0, 0);
        }
    }
    u64 t1 = now_ns();
    for (u64 c = 0; c < clients; c++) sys(SYS_wait4, -1, 0, 0, 0, 0);
    put("concur epoll clients="); put_u(clients); put(" conns="); put_u(conns);
    put(" rounds="); put_u(rounds); put(" requests="); put_u(requests);
    put(" req_per_s="); put_u(requests * 1000000000u / (t1 - t0));
    put(" ns_per_req="); put_u((t1 - t0) / (requests ? requests : 1)); put("\n");
}

__attribute__((used)) static void main2(u64 *sp) {
    s64 argc = (s64)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc >= 5 && streq(argv[1], "ring"))
        ring(atou(argv[2]), atou(argv[3]), atou(argv[4]));
    else if (argc >= 4 && streq(argv[1], "futex"))
        futex_pp(atou(argv[2]), atou(argv[3]));
    else if (argc >= 4 && streq(argv[1], "fan"))
        fan(atou(argv[2]), atou(argv[3]));
    else if (argc >= 5 && streq(argv[1], "sleep"))
        sleepers(atou(argv[2]), atou(argv[3]), atou(argv[4]));
    else if (argc >= 5 && streq(argv[1], "epoll"))
        epoll_bench(atou(argv[2]), atou(argv[3]), atou(argv[4]));
    else
        die("usage: concur ring|futex|fan|sleep|epoll ...");
    exit_(0);
}

__asm__(".global _start\n_start:\n\tmov x0, sp\n\tbl main2\n");
