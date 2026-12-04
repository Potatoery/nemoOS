# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# Microbenchmarks for nemoOS vs native, run inside the guest. Each prints
# "PERF <name> <value> <unit>"; lower is better unless the unit says /s.
import os, subprocess, time, mmap, sys, statistics
def t(cmd):
    s = time.perf_counter(); subprocess.run(cmd, shell=True, check=False,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); return time.perf_counter() - s
def out(name, v, unit): print("PERF %s %.4f %s" % (name, v, unit), flush=True)
N = 1_000_000
# syscalls: dd moves one byte per read+write pair
out("syscall_rw_pair_ns", t(f"dd if=/dev/zero of=/dev/null bs=1 count={N}") / N * 1e9, "ns")
# getppid through Python, minus Python's own loop cost
s = time.perf_counter()
for _ in range(200_000): os.getppid()
a = time.perf_counter() - s
s = time.perf_counter()
for _ in range(200_000): pass
b = time.perf_counter() - s
out("syscall_getppid_ns", (a - b) / 200_000 * 1e9, "ns")
# fork + wait
s = time.perf_counter()
for _ in range(2000):
    pid = os.fork()
    if pid == 0: os._exit(0)
    os.waitpid(pid, 0)
out("fork_wait_us", (time.perf_counter() - s) / 2000 * 1e6, "us")
# fork + exec (busybox true)
out("fork_exec_us", t("i=0; while [ $i -lt 1000 ]; do /bin/true; i=$((i+1)); done") / 1000 * 1e6, "us")
# pipe round trip between two processes, both free to run anywhere
r1, w1 = os.pipe(); r2, w2 = os.pipe(); RT = 50_000
pid = os.fork()
if pid == 0:
    for _ in range(RT):
        os.read(r1, 1); os.write(w2, b"x")
    os._exit(0)
s = time.perf_counter()
for _ in range(RT):
    os.write(w1, b"x"); os.read(r2, 1)
el = time.perf_counter() - s; os.waitpid(pid, 0)
out("pipe_roundtrip_us", el / RT * 1e6, "us")
# same, both pinned to one CPU
pid = os.fork()
if pid == 0:
    os.sched_setaffinity(0, {1})
    for _ in range(RT):
        os.read(r1, 1); os.write(w2, b"x")
    os._exit(0)
os.sched_setaffinity(0, {1})
s = time.perf_counter()
for _ in range(RT):
    os.write(w1, b"x"); os.read(r2, 1)
el = time.perf_counter() - s; os.waitpid(pid, 0)
os.sched_setaffinity(0, {0, 1, 2, 3})
out("pipe_roundtrip_1cpu_us", el / RT * 1e6, "us")
# page faults: touch 256 MB of fresh anonymous memory
sz = 256 << 20
s = time.perf_counter()
m = mmap.mmap(-1, sz, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
for i in range(0, sz, 4096): m[i] = 1
el = time.perf_counter() - s; m.close()
out("pagefault_us", el / (sz // 4096) * 1e6, "us")
# tmpfs write throughput
el = t("dd if=/dev/zero of=/tmp/perf.f bs=1M count=512 && rm -f /tmp/perf.f")
out("tmpfs_write_MBps", 512 / el, "MB/s")
