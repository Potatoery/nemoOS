// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// A cgroup frozen and thawed while its tasks fsync, pass bytes in poll() and
// signal each other: each freeze traps every task in do_freezer_trap and each
// thaw wakes it there, racing the wake-ups the work itself makes. A soak met
// a task that left the frozen state twice (cgroup_leave_frozen's count went
// below zero) and then resumed a wait whose frame was gone.
//   freezewake <cgroup dir> <workers> <seconds>
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t hits;

static void on_usr1(int sig) {
    (void)sig;
    hits++;
}

// Writes a line to a cgroup control file, or dies saying which.
static void put(const char *dir, const char *file, const char *val) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    int fd = open(path, O_WRONLY);
    if (fd < 0 || write(fd, val, strlen(val)) < 0) {
        printf("FREEZEWAKE %s: %s\n", path, strerror(errno));
        exit(2);
    }
    close(fd);
}

// One worker: fdatasync a block, pass a byte to its partner after poll(),
// and signal the partner, until killed.
static void work(int id, int fd, pid_t partner) {
    char path[64], buf[4096];
    snprintf(path, sizeof path, "/var/tmp/fw.%d", id);
    int f = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
    memset(buf, id, sizeof buf);
    for (unsigned long n = 0;; n++) {
        if (pwrite(f, buf, sizeof buf, (n % 64) * sizeof buf) > 0) fdatasync(f);
        char c = 0;
        if (write(fd, &c, 1) < 0 && errno != EINTR && errno != EAGAIN) _exit(3);
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 100) > 0 && read(fd, &c, 1) < 0 && errno != EINTR && errno != EAGAIN) _exit(4);
        if (partner > 0) kill(partner, SIGUSR1);
    }
}

// Freezes and thaws the cgroup as fast as it settles, for the given time.
// Reports the cycles, and any worker that died on its own.
int main(int argc, char **argv) {
    const char *cg = argc > 1 ? argv[1] : "/sys/fs/cgroup/fw";
    int workers = argc > 2 ? atoi(argv[2]) : 8;
    int seconds = argc > 3 ? atoi(argv[3]) : 60;
    signal(SIGUSR1, on_usr1);
    pid_t *pids = calloc(workers, sizeof *pids);
    char me[32];
    for (int i = 0; i < workers; i += 2) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv)) return 2;
        for (int k = 0; k < 2 && i + k < workers; k++) {
            pid_t p = fork();
            if (p == 0) {
                snprintf(me, sizeof me, "%d", getpid());
                put(cg, "cgroup.procs", me);
                close(sv[1 - k]);
                work(i + k, sv[k], k ? pids[i] : 0);
            }
            pids[i + k] = p;
        }
        close(sv[0]);
        close(sv[1]);
    }
    struct timespec gap = { 0, 2 * 1000 * 1000 };
    time_t end = time(NULL) + seconds;
    unsigned long cycles = 0;
    while (time(NULL) < end) {
        put(cg, "cgroup.freeze", "1");
        nanosleep(&gap, NULL);
        put(cg, "cgroup.freeze", "0");
        nanosleep(&gap, NULL);
        cycles++;
        int st;
        pid_t dead = waitpid(-1, &st, WNOHANG);
        if (dead > 0) {
            printf("FREEZEWAKE worker %d died, status %#x, after %lu cycles\n",
                   dead, st, cycles);
            fflush(stdout);
            put(cg, "cgroup.kill", "1");
            return 1;
        }
    }
    put(cg, "cgroup.kill", "1");
    while (wait(NULL) > 0) {}
    printf("FREEZEWAKE ok %d workers %d s %lu cycles\n", workers, seconds, cycles);
    return 0;
}
