# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# Kernel instructions per operation, counted by the PMU on CPU 1 with every
# process of the test pinned there (a CPU-wide counter: it does not depend
# on the kernel switching per-task counters). Meant for QEMU TCG with
# -icount shift=0, where the instruction count is exact. Prints
# "KINSTR <op> <instructions per op>" after subtracting a loop that makes
# no system call.
import ctypes, os, struct, sys, mmap
libc = ctypes.CDLL(None, use_errno=True)
SYS_perf_event_open = 241
attr = bytearray(136)
struct.pack_into("<IIQ", attr, 0, 0, 136, 1)          # HARDWARE, size, INSTRUCTIONS
struct.pack_into("<Q", attr, 40, (1 << 0) | (1 << 4) | (1 << 6))   # disabled, exclude_user, exclude_hv
buf = (ctypes.c_char * 136).from_buffer(attr)
fd = libc.syscall(SYS_perf_event_open, buf, -1, 1, -1, 0)
if fd < 0:
    print("KINSTR perf_event_open failed errno=%d" % ctypes.get_errno()); sys.exit(1)
ENABLE, DISABLE, RESET = 0x2400, 0x2401, 0x2403
def count(f, n):
    libc.ioctl(fd, RESET, 0); libc.ioctl(fd, ENABLE, 0)
    f(n)
    libc.ioctl(fd, DISABLE, 0)
    return struct.unpack("<Q", os.read(fd, 8))[0]
os.sched_setaffinity(0, {1})
def empty(n):
    for _ in range(n): pass
def getppid(n):
    for _ in range(n): os.getppid()
zr = os.open("/dev/zero", os.O_RDONLY); nl = os.open("/dev/null", os.O_WRONLY)
def rw(n):
    for _ in range(n): os.write(nl, os.read(zr, 1))
r1, w1 = os.pipe(); r2, w2 = os.pipe()
def pipe_rt(n):
    pid = os.fork()
    if pid == 0:
        for _ in range(n): os.read(r1, 1); os.write(w2, b"x")
        os._exit(0)
    for _ in range(n): os.write(w1, b"x"); os.read(r2, 1)
    os.waitpid(pid, 0)
def forkwait(n):
    for _ in range(n):
        pid = os.fork()
        if pid == 0: os._exit(0)
        os.waitpid(pid, 0)
def fault(n):
    m = mmap.mmap(-1, n * 4096, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
    for i in range(0, n * 4096, 4096): m[i] = 1
    m.close()
blk = b"\0" * 65536
def tmpfs(n):
    f = os.open("/tmp/ki.f", os.O_WRONLY | os.O_CREAT | os.O_TRUNC)
    for _ in range(n): os.write(f, blk)
    os.close(f); os.unlink("/tmp/ki.f")
N = int(sys.argv[1]) if len(sys.argv) > 1 else 5000
base = count(empty, N) / N
for name, f, n in (("getppid", getppid, N), ("rw_1byte", rw, N), ("pipe_rt_1cpu", pipe_rt, N // 5),
                   ("fork_wait", forkwait, 200), ("page_fault", fault, N), ("tmpfs_64k", tmpfs, 1000)):
    c = count(f, n)
    print("KINSTR %s %.0f" % (name, c / n - base), flush=True)
print("KINSTR empty_loop %.0f" % base, flush=True)
