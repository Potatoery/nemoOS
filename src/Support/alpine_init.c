// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Jeongcheol, Kim
// PID 1 bridge into the Alpine userspace shell.

static inline long syscall3(long number, long arg0, long arg1, long arg2) {
    register long x0 asm("x0") = arg0;
    register long x1 asm("x1") = arg1;
    register long x2 asm("x2") = arg2;
    register long x8 asm("x8") = number;
    asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

static inline long syscall5(long number, long arg0, long arg1, long arg2,
                            long arg3, long arg4) {
    register long x0 asm("x0") = arg0;
    register long x1 asm("x1") = arg1;
    register long x2 asm("x2") = arg2;
    register long x3 asm("x3") = arg3;
    register long x4 asm("x4") = arg4;
    register long x8 asm("x8") = number;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8)
                 : "memory");
    return x0;
}

static unsigned long string_length(const char *string) {
    unsigned long length = 0;
    while (string[length]) ++length;
    return length;
}

static void write_error(const char *message) {
    syscall3(64, 2, (long)message, (long)string_length(message));
}

#define AT_FDCWD -100
#define EBUSY 16
#define EEXIST 17

static int ensure_directory(const char *path) {
    long result = syscall3(34, AT_FDCWD, (long)path, 0755);
    return result == 0 || result == -EEXIST;
}

static int mount_filesystem(const char *source, const char *target,
                            const char *type) {
    if (!ensure_directory(target)) return 0;

    long result = syscall5(40, (long)source, (long)target, (long)type, 0, 0);
    return result == 0 || result == -EBUSY;
}

static inline long syscall2(long number, long arg0, long arg1) {
    return syscall3(number, arg0, arg1, 0);
}

// Bring the loopback interface up, as an init system's networking would:
// socket(AF_INET, SOCK_DGRAM) and SIOCGIFFLAGS/SIOCSIFFLAGS on "lo" with
// IFF_UP. The network tests connect to 127.0.0.1 and ::1.
struct nemo_ifreq {
    char name[16];
    short flags;
    char pad[22];
};

static void loopback_up(void) {
    long fd = syscall3(198, 2, 2, 0);          /* socket(AF_INET, SOCK_DGRAM) */
    if (fd < 0) return;
    struct nemo_ifreq req = {{'l', 'o'}, 0, {0}};
    if (syscall3(29, fd, 0x8913, (long)&req) == 0) {   /* SIOCGIFFLAGS */
        req.flags |= 0x1;                               /* IFF_UP */
        syscall3(29, fd, 0x8914, (long)&req);           /* SIOCSIFFLAGS */
    }
    syscall2(57, fd, 0);                                /* close */
}

static void halt(void) {
    for (;;) asm volatile("wfe");
}

void _start(void) {
    char *argv[] = {"sh", "-i", 0};
    char *envp[] = {
        "HOME=/", "PATH=/bin:/sbin:/usr/bin:/usr/sbin",
        "TERM=linux", "PS1=nemoOS-user# ", 0
    };

    if (!mount_filesystem("devtmpfs", "/dev", "devtmpfs") ||
        !mount_filesystem("proc", "/proc", "proc") ||
        !mount_filesystem("sysfs", "/sys", "sysfs") ||
        !mount_filesystem("tmpfs", "/run", "tmpfs") ||
        !mount_filesystem("tmpfs", "/tmp", "tmpfs")) {
        write_error("nemoOS: failed to initialize Alpine virtual filesystems\n");
        halt();
    }

    // What a distribution's init mounts besides: ptys (ioctl01, openpty),
    // POSIX message queues (mq_open), POSIX shared memory (shm_open). Not
    // fatal: a test that needs one fails on its own.
    mount_filesystem("devpts", "/dev/pts", "devpts");
    mount_filesystem("mqueue", "/dev/mqueue", "mqueue");
    mount_filesystem("tmpfs", "/dev/shm", "tmpfs");
    loopback_up();

    syscall3(221, (long)"/bin/sh", (long)argv, (long)envp);

    write_error("nemoOS: failed to execute Alpine /bin/sh\n");
    halt();
}
