# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
# The guest half of tools/bench/host/tcg_instruction_trace.py: one operation, repeated, on CPU 1,
# between the two markers the host turns QEMU's execution log on and off at.
#   python3 /guest/ktrace_guest.py <op> <n>
import os, sys, mmap, time, socket
op, n = sys.argv[1], int(sys.argv[2])
if op.endswith("ag"):                     # the same operation in a session, so a task group, of its own
    op = op[:-2]
    if os.fork():
        os.wait()
        os._exit(0)
    os.setsid()
if not op.startswith("hb"): os.sched_setaffinity(0, {1})
zr = os.open("/dev/zero", os.O_RDONLY); nl = os.open("/dev/null", os.O_WRONLY)
r1, w1 = os.pipe(); r2, w2 = os.pipe()
s1, s2 = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
blk = b"\0" * 65536
if op == "fileio":                        # sysbench fileio rndrw: ext4 on the disk HVF_DRIVE gives
    import random
    os.system("mkfs.ext4 -q -F /dev/vda && mkdir -p /mnt/f && mount /dev/vda /mnt/f")
    files = []
    for i in range(8):
        fd = os.open(f"/mnt/f/f{i}", os.O_RDWR | os.O_CREAT)
        for _ in range(64 * 64): os.write(fd, blk[:16384])
        files.append(fd)
    for fd in files: os.fsync(fd)
    rnd = random.Random(1)
    buf16 = b"x" * 16384
def run(k):
    if op == "getppid":
        for _ in range(k): os.getppid()
    elif op == "rw":
        for _ in range(k): os.write(nl, os.read(zr, 1))
    elif op == "pipe":
        pid = os.fork()
        if pid == 0:
            for _ in range(k): os.read(r1, 1); os.write(w2, b"x")
            os._exit(0)
        for _ in range(k): os.write(w1, b"x"); os.read(r2, 1)
        os.waitpid(pid, 0)
    elif op == "sock":                    # the pipe round trip over a Unix stream socket pair
        pid = os.fork()
        if pid == 0:
            for _ in range(k): s2.recv(1); s2.send(b"x")
            os._exit(0)
        for _ in range(k): s1.send(b"x"); s1.recv(1)
        os.waitpid(pid, 0)
    elif op == "fork":
        for _ in range(k):
            pid = os.fork()
            if pid == 0: os._exit(0)
            os.waitpid(pid, 0)
    elif op == "fault":
        m = mmap.mmap(-1, k * 4096, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
        for i in range(0, k * 4096, 4096): m[i] = 1
        m.close()
    elif op == "tmpfs":                   # 16 MB files, written and removed
        while k > 0:
            f = os.open("/tmp/kt.f", os.O_WRONLY | os.O_CREAT | os.O_TRUNC)
            for _ in range(min(k, 256)): os.write(f, blk)
            os.close(f); os.unlink("/tmp/kt.f")
            k -= 256
    elif op == "sleep":                   # a 200 us timer: arm, block, idle, interrupt, wake
        for _ in range(k): time.sleep(0.0002)
    elif op == "fileio":                  # 16 KB random reads and writes, 3:2, fsync every 100
        for i in range(k):
            fd = files[rnd.randrange(8)]; off = rnd.randrange(64 * 64) * 16384
            if rnd.random() < 0.6: os.pread(fd, 16384, off)
            else: os.pwrite(fd, buf16, off)
            if i % 100 == 99:
                for f in files: os.fsync(f)
    elif op in ("hbsock", "hbsmall", "hbtiny"):     # hackbench over socket pairs, on every CPU
        import subprocess
        g, loops = {"hbsock": ("10", "1000"), "hbsmall": ("2", "50"), "hbtiny": ("1", "10")}[op]
        for _ in range(k):
            subprocess.run(["/opt/ltp/testcases/bin/hackbench", g, "process", loops],
                           stdout=subprocess.DEVNULL)
run(max(1, n // 10))                      # warm the paths and the caches
print("KT-GO", flush=True)
sys.stdin.readline()
run(n)
print("KT-STOP", flush=True)
