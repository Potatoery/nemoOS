#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""The host CPU's counters for a kernel's operation under HVF.

  tools/bench/host/hvf_host_counters.py <kernel image> <op> <n> <out.trace>

Boots the kernel under QEMU with HVF, runs tools/bench/guest/ktrace_guest.py
<op> <n> pinned to CPU 1, and while the operation repeats records QEMU with
Instruments' CPU Counters template (xctrace, CPU Bottlenecks mode): cycles,
and where the pipeline lost them -- instruction delivery, discarded
(mispredicted) work, processing -- per thread. The guest's vCPUs are QEMU's
threads. n should keep the operation going longer than the recording.
"""
import atexit, bisect, collections, json, os, re, shutil, signal, socket, subprocess, sys, tempfile, time
import bench_initramfs

image, op, n, out = sys.argv[1], sys.argv[2], int(sys.argv[3]), sys.argv[4]
root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
work = tempfile.mkdtemp(prefix="hvfpmc-")
initrd = bench_initramfs.stage(root, work)
ser, qmp = (os.path.join(work, x) for x in ("serial.sock", "qmp.sock"))

qemu = subprocess.Popen([
    "qemu-system-aarch64", "-machine", "virt,accel=hvf", "-cpu", "host", "-m", "2048M", "-smp", "4",
    "-display", "none", "-monitor", "none",
    "-chardev", f"socket,id=ser0,path={ser},server=on,wait=off", "-serial", "chardev:ser0",
    "-qmp", f"unix:{qmp},server=on,wait=off",
    "-kernel", image, "-initrd", initrd,
    "-append", "rdinit=/init mitigations=off nokaslr"],
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

# The run's directory holds a staged initramfs, a quarter of a gigabyte: gone
# however the run ends, a kill too (tcg_instruction_trace.py does the same).
def cleanup():
    if qemu.poll() is None: qemu.kill()
    shutil.rmtree(work, ignore_errors=True)
atexit.register(cleanup)
signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))

def connect(path):
    for _ in range(100):
        try:
            s = socket.socket(socket.AF_UNIX); s.connect(path); return s
        except OSError:
            time.sleep(0.1)
    raise SystemExit(f"cannot connect {path}")

s = connect(ser); s.settimeout(1.0)
q = connect(qmp); qf = q.makefile("rw")
def qcmd(cmd, **args):
    qf.write(json.dumps({"execute": cmd, "arguments": args} if args else {"execute": cmd}) + "\n"); qf.flush()
    while True:
        r = json.loads(qf.readline())
        if "return" in r or "error" in r:
            return r
qf.readline(); qcmd("qmp_capabilities")
def hmp(line):
    return qcmd("human-monitor-command", **{"command-line": line})

buf = b""
def wait_for(token, limit):
    global buf
    end = time.time() + limit
    while time.time() < end:
        try:
            d = s.recv(65536)
            if d: buf += d
        except socket.timeout:
            pass
        if token in buf:
            buf = buf[buf.index(token) + len(token):]
            return
    raise SystemExit(f"timeout waiting for {token!r}")

wait_for(b"nemoOS-user#", 600)
time.sleep(2)
for ch in f"python3 /guest/ktrace_guest.py {op} {n}\n":
    s.sendall(ch.encode()); time.sleep(0.01)
wait_for(b"KT-GO", 600)
s.sendall(b"\n")
time.sleep(1)
subprocess.run(["xcrun", "xctrace", "record", "--template", "CPU Counters", "--time-limit",
                "3s", "--output", out, "--attach", str(qemu.pid)],
               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
wait_for(b"KT-STOP", 3600)
qcmd("quit"); qemu.wait()
print(f"{op}: recorded -> {out}")
