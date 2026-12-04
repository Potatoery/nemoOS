#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
"""Where a kernel's time goes under HVF, per function, by sampling.

  tools/bench/host/hvf_profile.py <kernel image> <elf with symbols> <op> <n> <out.tsv>

Boots the kernel under QEMU with HVF, runs tools/bench/guest/ktrace_guest.py
<op> <n> pinned to CPU 1, and while the operation repeats reads CPU 1's
program counter through the monitor, as often as the monitor answers. Each
read stops the vCPU, so the samples land where its time goes, not where its
instructions are: a function that waits on memory or a mispredicted branch
gets more samples than its instruction count (tools/bench/host/tcg_instruction_trace.py) would
give it. Writes "<symbol>\t<share of samples>" over the kernel's samples,
with user space and the sample count in the header.
"""
import atexit, bisect, collections, json, os, re, shutil, signal, socket, subprocess, sys, tempfile, time
import bench_initramfs

image, elf, op, n, out = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5]
root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
work = tempfile.mkdtemp(prefix="hvfprof-")
initrd = bench_initramfs.stage(root, work)
ser, qmp, log = (os.path.join(work, x) for x in ("serial.sock", "qmp.sock", "unused.log"))

qemu = subprocess.Popen([
    "qemu-system-aarch64", "-machine", "virt,accel=hvf", "-cpu", "host", "-m", "2048M", "-smp", "4",
    "-display", "none", "-monitor", "none", "-D", log,
    "-chardev", f"socket,id=ser0,path={ser},server=on,wait=off", "-serial", "chardev:ser0",
    "-qmp", f"unix:{qmp},server=on,wait=off",
    "-kernel", image, "-initrd", initrd,
    *(["-drive", f"file={os.environ['HVF_DRIVE']},if=virtio,format=raw"] if os.environ.get("HVF_DRIVE") else []),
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
s.setblocking(False)
s.sendall(b"\n")
pcs = collections.Counter()
t0 = time.time()
while True:
    try:
        d = s.recv(65536)
        if d: buf += d
    except (BlockingIOError, socket.timeout):
        pass
    if b"KT-STOP" in buf: break
    r = hmp("info registers -a").get("return", "")
    m = re.search(r"CPU#1\b.*?PC=([0-9a-f]+)", r, re.S)
    if m: pcs[int(m.group(1), 16)] += 1
secs = time.time() - t0
qcmd("quit"); qemu.wait()

syms = []
for line in subprocess.run(["llvm-nm", "-n", "--defined-only", elf], capture_output=True,
                           text=True).stdout.splitlines():
    p = line.split()
    if len(p) >= 3 and p[1] in "tTwW":
        syms.append((int(p[0], 16), p[2]))
addrs = [a for a, _ in syms]
def sym(pc):
    i = bisect.bisect_right(addrs, pc) - 1
    return syms[i][1] if i >= 0 else "?"
per = collections.Counter()
user = 0
for pc, c in pcs.items():
    if pc < 0xffff000000000000: user += c
    else: per[sym(pc)] += c
k = sum(per.values()); allc = k + user
with open(out, "w") as o:
    o.write(f"#samples\t{allc}\n#kernel\t{k / max(allc, 1):.4f}\n#seconds\t{secs:.3f}\n")
    for name, c in per.most_common():
        o.write(f"{name}\t{c / max(k, 1):.5f}\n")
# The kernel's sampled instructions, by count: "<pc>\t<symbol+offset>\t<share>".
with open(out + ".pcs", "w") as o:
    for pc, c in pcs.most_common():
        if pc >= 0xffff000000000000:
            i = bisect.bisect_right(addrs, pc) - 1
            o.write(f"{pc:x}\t{syms[i][1]}+{pc - syms[i][0]:#x}\t{c / max(k, 1):.5f}\n")
print(f"{op}: {allc} samples, {k / max(allc, 1):.1%} in the kernel, {secs:.1f} s -> {out}")
