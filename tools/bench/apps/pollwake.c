// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// Lost wake-ups at poll(): pairs of threads pass a byte back and forth over a
// socketpair, each side waiting in poll() before it reads, as a libpq client
// waits for its server. With no more threads than CPUs, most hand-offs wake
// a sleeper on another CPU. A pair that makes no progress for STALL_S seconds
// while its byte is queued is a wake-up lost; the run stops and says so.
//   pollwake <pairs> <seconds>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define STALL_S 10

// One side of a pair: its socket, and how many bytes it has passed on.
struct side {
    int fd;
    int starts;
    atomic_ulong passes;
};

static atomic_int stop;

// Wait in poll() until the byte is there, read it, send it back.
static void *run_side(void *arg) {
    struct side *s = arg;
    char c = 0;
    if (s->starts && write(s->fd, &c, 1) != 1) exit(2);
    while (!atomic_load(&stop)) {
        struct pollfd p = { .fd = s->fd, .events = POLLIN };
        if (poll(&p, 1, -1) < 0) continue;
        if (read(s->fd, &c, 1) != 1) exit(3);
        atomic_fetch_add(&s->passes, 1);
        if (write(s->fd, &c, 1) != 1) exit(4);
    }
    return NULL;
}

// Every second, each pair's progress; a pair still for STALL_S seconds is
// reported with what each side has queued, and the run ends with status 1.
int main(int argc, char **argv) {
    int pairs = argc > 1 ? atoi(argv[1]) : 16;
    int seconds = argc > 2 ? atoi(argv[2]) : 60;
    struct side *sides = calloc(2 * pairs, sizeof *sides);
    unsigned long *last = calloc(pairs, sizeof *last);
    int *still = calloc(pairs, sizeof *still);
    pthread_t t;
    for (int i = 0; i < pairs; i++) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return 2;
        sides[2 * i] = (struct side){ .fd = sv[0], .starts = 1 };
        sides[2 * i + 1] = (struct side){ .fd = sv[1] };
        pthread_create(&t, NULL, run_side, &sides[2 * i]);
        pthread_create(&t, NULL, run_side, &sides[2 * i + 1]);
    }
    for (int s = 1; s <= seconds; s++) {
        sleep(1);
        for (int i = 0; i < pairs; i++) {
            unsigned long n = atomic_load(&sides[2 * i].passes) +
                              atomic_load(&sides[2 * i + 1].passes);
            still[i] = n == last[i] ? still[i] + 1 : 0;
            last[i] = n;
            if (still[i] < STALL_S) continue;
            int q0 = 0, q1 = 0;
            ioctl(sides[2 * i].fd, FIONREAD, &q0);
            ioctl(sides[2 * i + 1].fd, FIONREAD, &q1);
            printf("POLLWAKE stall pair %d after %d s: %lu passes, queued %d/%d\n",
                   i, s, n, q0, q1);
            fflush(stdout);
            _exit(1);
        }
    }
    unsigned long total = 0;
    for (int i = 0; i < pairs; i++) total += last[i];
    printf("POLLWAKE ok %d pairs %d s %lu passes\n", pairs, seconds, total);
    return 0;
}
